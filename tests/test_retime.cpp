// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "ts_retime.h"

#include <vector>

using namespace vdrfe;

namespace {

// one TS packet on `pid` starting a video PES with PTS (and DTS)
std::vector<uint8_t> pes_packet(int pid, int64_t pts, int64_t dts = -1, bool adaptation = false)
{
  std::vector<uint8_t> p(188, 0xff);
  p[0] = 0x47;
  p[1] = uint8_t(0x40 | (pid >> 8));
  p[2] = uint8_t(pid);
  p[3] = adaptation ? 0x30 : 0x10;
  size_t h = 4;
  if (adaptation) {
    p[4] = 7;  // adaptation field length
    p[5] = 0x10;
    h += 8;
  }
  uint8_t *e = &p[h];
  e[0] = 0; e[1] = 0; e[2] = 1; e[3] = 0xe0;
  e[4] = 0; e[5] = 0;
  e[6] = 0x80;
  e[7] = dts >= 0 ? 0xc0 : 0x80;
  e[8] = dts >= 0 ? 10 : 5;
  TsRetimer::write_ts(e + 9, dts >= 0 ? 3 : 2, pts);
  if (dts >= 0)
    TsRetimer::write_ts(e + 14, 1, dts);
  return p;
}

int64_t pts_of(const std::vector<uint8_t> &p, bool adaptation = false, bool dts = false)
{
  size_t h = adaptation ? 12 : 4;
  return TsRetimer::read_ts(&p[h + (dts ? 14 : 9)]);
}

} // namespace

TEST(retime_ts_roundtrip)
{
  uint8_t b[5];
  for (int64_t v : {INT64_C(0), INT64_C(1), INT64_C(90000), (INT64_C(1) << 33) - 1, INT64_C(5248473600)}) {
    TsRetimer::write_ts(b, 2, v);
    CHECK_EQ(TsRetimer::read_ts(b), v);
    CHECK_EQ(b[0] >> 4, 2);
    CHECK((b[0] & 1) && (b[2] & 1) && (b[4] & 1));  // marker bits
  }
}

TEST(retime_rewinding_iframes_get_even_timeline)
{
  TsRetimer r;
  r.start(0x100, 3600);  // one picture every 40 ms
  const int64_t orig[] = {900000, 856800, 813600, 770400};  // running backwards
  std::vector<std::vector<uint8_t>> pk;
  for (int64_t o : orig) {
    pk.push_back(pes_packet(0x100, o));
    r.process(pk.back().data(), 188);
  }
  for (size_t i = 0; i < 4; i++)
    CHECK_EQ(pts_of(pk[i]), 900000 + int64_t(i) * 3600);
  // positions reported back are the original ones
  CHECK_EQ(r.original_for(900000), 900000);
  CHECK_EQ(r.original_for(900000 + 3600 + 1000), 856800);
  CHECK_EQ(r.original_for(900000 + 3 * 3600 + 50000), 770400);
  CHECK_EQ(r.original_for(1000), 900000);  // nothing shown yet: trick start
  CHECK_EQ(r.original_for(-1), 900000);
}

TEST(retime_keeps_fields_together_and_dts)
{
  TsRetimer r;
  r.start(0x100, 3600);
  auto a = pes_packet(0x100, 100000, 96400);
  auto b = pes_packet(0x100, 101800);              // second field, +20 ms
  auto c = pes_packet(0x100, 200000, 196400, true);  // next I-frame, adaptation field
  auto other = pes_packet(0x101, 5);                 // other pid untouched
  r.process(a.data(), 188);
  r.process(b.data(), 188);
  r.process(c.data(), 188);
  r.process(other.data(), 188);
  CHECK_EQ(pts_of(a), 100000);
  CHECK_EQ(pts_of(a, false, true), 100000);  // DTS = PTS
  CHECK_EQ(pts_of(b), 101800);
  CHECK_EQ(pts_of(c, true), 103600);
  CHECK_EQ(pts_of(c, true, true), 103600);
  CHECK_EQ(pts_of(other), 5);
}

TEST(retime_inactive_and_reset)
{
  TsRetimer r;
  auto a = pes_packet(0x100, 1234);
  r.process(a.data(), 188);
  CHECK_EQ(pts_of(a), 1234);  // not started
  r.start(0x100, 3600);
  r.process(a.data(), 188);
  CHECK(r.has_timeline());
  r.reset_timeline();
  CHECK(!r.has_timeline());
  CHECK_EQ(r.original_for(1234), -1);
  // wraps around 2^33
  r.start(0x100, 9000);
  auto w1 = pes_packet(0x100, (INT64_C(1) << 33) - 4500);
  auto w2 = pes_packet(0x100, 9000);  // next picture, after the wrap
  r.process(w1.data(), 188);
  r.process(w2.data(), 188);
  CHECK_EQ(pts_of(w2), 4500);  // (2^33 - 4500 + 9000) mod 2^33
  CHECK_EQ(r.original_for(4500), 9000);
  CHECK_EQ(r.original_for((INT64_C(1) << 33) - 100), (INT64_C(1) << 33) - 4500);
}
