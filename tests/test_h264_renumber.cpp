// SPDX-License-Identifier: GPL-2.0-or-later
#include "h264_renumber.h"
#include "minitest.h"

#include <vector>

using namespace vdrfe;

namespace {

struct BitWriter {
  std::vector<uint8_t> b;
  size_t n = 0;
  void u(int bits, uint32_t v)
  {
    for (int i = bits - 1; i >= 0; i--, n++) {
      if (n % 8 == 0)
        b.push_back(0);
      if ((v >> i) & 1)
        b.back() |= uint8_t(0x80 >> (n % 8));
    }
  }
  void ue(uint32_t v)
  {
    v++;
    int len = 0;
    while ((v >> len) > 1)
      len++;
    u(len, 0);
    u(len + 1, v);
  }
  void se(int32_t v) { ue(v > 0 ? uint32_t(2 * v - 1) : uint32_t(-2 * v)); }
  std::vector<uint8_t> rbsp()  // with stop bit
  {
    u(1, 1);
    while (n % 8)
      u(1, 0);
    return b;
  }
};

std::vector<uint8_t> escape(const std::vector<uint8_t> &r)
{
  std::vector<uint8_t> o;
  int z = 0;
  for (uint8_t c : r) {
    if (z >= 2 && c <= 3) {
      o.push_back(3);
      z = 0;
    }
    o.push_back(c);
    z = c == 0 ? z + 1 : 0;
  }
  return o;
}

std::vector<uint8_t> nal(uint8_t hdr, const std::vector<uint8_t> &rbsp)
{
  std::vector<uint8_t> o = {0, 0, 0, 1, hdr};
  auto e = escape(rbsp);
  o.insert(o.end(), e.begin(), e.end());
  return o;
}

// High profile SPS with a scaling matrix, interlaced (frame_mbs_only 0),
// log2_max_frame_num 9, POC type 0 with log2_max_poc_lsb 8
std::vector<uint8_t> sps()
{
  BitWriter w;
  w.u(8, 100); w.u(16, 0x0028); w.ue(0);
  w.ue(1); w.ue(0); w.ue(0); w.u(1, 0);
  w.u(1, 1);                         // seq_scaling_matrix_present
  w.u(1, 1);                         // list 0 present
  for (int j = 0; j < 16; j++) w.se(j == 0 ? 8 : 1);
  for (int l = 1; l < 8; l++) w.u(1, 0);
  w.ue(5); w.ue(0); w.ue(4);         // log2 frame_num 9, poc type 0, lsb 8
  w.ue(4); w.u(1, 0); w.ue(119); w.ue(33); w.u(1, 0);
  w.u(1, 1); w.u(1, 1);              // direct_8x8, no cropping...
  return nal(0x67, w.rbsp());
}

std::vector<uint8_t> pps()
{
  BitWriter w;
  w.ue(0); w.ue(0); w.u(1, 1); w.u(1, 0);
  return nal(0x68, w.rbsp());
}

// field slice with frame_num/poc; some payload bytes after the header
std::vector<uint8_t> slice(bool idr, int fn, bool bottom, int lsb, uint8_t fill = 0x55)
{
  BitWriter w;
  w.ue(0); w.ue(idr ? 7 : 5); w.ue(0);
  w.u(9, uint32_t(fn));
  w.u(1, 1); w.u(1, bottom);          // field_pic, bottom
  if (idr) w.ue(0);
  w.u(8, uint32_t(lsb));
  for (int i = 0; i < 40; i++) w.u(8, fill);
  return nal(idr ? 0x65 : 0x21, w.rbsp());
}

struct Parsed { int fn, lsb; };

Parsed parse_slice(const std::vector<uint8_t> &es, size_t at)
{
  // at: offset of the NAL header byte; unescape the header area
  std::vector<uint8_t> r;
  int z = 0;
  for (size_t i = at + 1; i < es.size() && r.size() < 16; i++) {
    uint8_t c = es[i];
    if (z >= 2 && c == 3) { z = 0; continue; }
    r.push_back(c);
    z = c == 0 ? z + 1 : 0;
  }
  size_t pos = 0;
  auto u = [&](int n) { uint32_t v = 0; for (int i = 0; i < n; i++, pos++) v = (v << 1) | ((r[pos / 8] >> (7 - pos % 8)) & 1); return v; };
  auto ue = [&]() { int zc = 0; while (!u(1)) zc++; return (1u << zc) - 1 + u(zc); };
  ue(); ue(); ue();
  Parsed p;
  p.fn = int(u(9));
  if (u(1)) u(1);
  if ((es[at] & 0x1f) == 5) ue();
  p.lsb = int(u(8));
  return p;
}

std::vector<size_t> slice_offsets(const std::vector<uint8_t> &es)
{
  std::vector<size_t> o;
  for (size_t i = 3; i < es.size(); i++)
    if (es[i - 1] == 1 && es[i - 2] == 0 && es[i - 3] == 0) {
      int t = es[i] & 0x1f;
      if (t == 1 || t == 5) o.push_back(i);
    }
  return o;
}

} // namespace

TEST(h264_renumber_counts_rewinding_pictures_upwards)
{
  std::vector<uint8_t> es = sps();
  auto p = pps();
  es.insert(es.end(), p.begin(), p.end());
  // three pictures (top I field + bottom P field), going backwards
  const int fns[] = {300, 200, 100}, lsbs[] = {120, 80, 40};
  for (int k = 0; k < 3; k++) {
    auto a = slice(false, fns[k], false, lsbs[k]);
    auto b = slice(false, fns[k], true, lsbs[k] + 1);
    es.insert(es.end(), a.begin(), a.end());
    es.insert(es.end(), b.begin(), b.end());
  }
  // feed in odd sized segments (TS packet payloads)
  std::vector<H264Renumber::Segment> segs;
  for (size_t off = 0; off < es.size(); off += 37)
    segs.emplace_back(es.data() + off, std::min<size_t>(37, es.size() - off));
  H264Renumber r;
  r.process(segs);
  auto offs = slice_offsets(es);
  CHECK_EQ(offs.size(), size_t(6));
  CHECK_EQ(r.rewritten(), size_t(6));
  for (int k = 0; k < 3; k++) {
    Parsed top = parse_slice(es, offs[2 * k]), bot = parse_slice(es, offs[2 * k + 1]);
    CHECK_EQ(top.fn, k);
    CHECK_EQ(bot.fn, k);
    CHECK_EQ(top.lsb, k * 8);
    CHECK_EQ(bot.lsb, k * 8 + 1);
  }
  // the payload after the headers is untouched
  CHECK_EQ(es[offs[5] + 20], uint8_t(0x55));
}

TEST(h264_renumber_rejects_impossible_sps)
{
  // log2_max_frame_num, poc type and log2_max_poc_lsb far out of range: as
  // int plus 4 they overflowed, and a negative one passed the check.
  for (int field = 0; field < 3; field++)
    for (uint32_t v : {13u, 0x7ffffffeu, 0x80000000u, 0xfffffff8u}) {
      BitWriter w;
      w.u(8, 77); w.u(16, 0x0028); w.ue(0);  // Main profile
      w.ue(field == 0 ? v : 5);
      w.ue(field == 1 ? v : 0);
      w.ue(field == 2 ? v : 4);
      w.ue(4); w.u(1, 0); w.ue(119); w.ue(33); w.u(1, 0);
      H264Renumber r;
      auto es = nal(0x67, w.rbsp());
      for (auto part : {pps(), slice(true, 3, false, 7)})
        es.insert(es.end(), part.begin(), part.end());
      auto before = es;
      r.process({{es.data(), es.size()}});
      CHECK_EQ(r.rewritten(), size_t(0));
      CHECK(es == before);
    }
  // a scaling list with an impossible step
  BitWriter w;
  w.u(8, 100); w.u(16, 0x0028); w.ue(0);
  w.ue(1); w.ue(0); w.ue(0); w.u(1, 0);
  w.u(1, 1); w.u(1, 1);
  w.ue(0xfffffffdu);  // +2147483647
  for (int i = 0; i < 40; i++) w.u(8, 0xff);
  auto es = nal(0x67, w.rbsp());
  H264Renumber r;
  r.process({{es.data(), es.size()}});
  CHECK_EQ(r.rewritten(), size_t(0));
}

TEST(h264_renumber_needs_parameter_sets_and_keeps_escaping_valid)
{
  // no SPS/PPS seen: slices are left alone
  auto s = slice(true, 7, false, 9);
  auto orig = s;
  H264Renumber r;
  r.process({{s.data(), s.size()}});
  CHECK(s == orig);
  CHECK_EQ(r.rewritten(), size_t(0));

  // with parameter sets: never create a start code or a stray 0x03
  std::vector<uint8_t> es = sps();
  auto p = pps();
  es.insert(es.end(), p.begin(), p.end());
  for (int k = 0; k < 40; k++) {
    auto a = slice(k == 0, 511 - k, false, 255 - 3 * k, 0x00);  // zero payload
    es.insert(es.end(), a.begin(), a.end());
  }
  size_t before = slice_offsets(es).size();
  H264Renumber r2;
  r2.process({{es.data(), es.size()}});
  CHECK_EQ(slice_offsets(es).size(), before);
  CHECK_EQ(r2.rewritten() + r2.skipped(), size_t(40));
  // inside every NAL unit: no 00 00 00/01/02 (would end the unit)
  int bad = 0;
  auto starts = slice_offsets(es);
  for (size_t k = 0; k < starts.size(); k++) {
    size_t e = k + 1 < starts.size() ? starts[k + 1] - 4 : es.size();
    for (size_t i = starts[k]; i + 2 < e; i++)
      if (es[i] == 0 && es[i + 1] == 0 && es[i + 2] <= 2)
        bad++;
  }
  CHECK_EQ(bad, 0);
  // all-zero payload: renumbering to 0 would create a start code, so at
  // least the first slice must have taken the safe path
  CHECK(r2.skipped() > 0);
  CHECK(r2.rewritten() > 0);
  CHECK_EQ(parse_slice(es, slice_offsets(es)[0]).fn, 511);
}
