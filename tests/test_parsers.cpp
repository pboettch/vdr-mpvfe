// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "stream_parsers.h"
#include "rle.h"

#include <random>

using namespace vdrfe;

namespace {

std::vector<uint8_t> osd_bytes(const OsdCommand &c)
{
  std::vector<uint8_t> out;
  const char *tag = "OSDCMD\r\n";
  out.insert(out.end(), tag, tag + 8);
  uint8_t hdr[62];
  write_osd_header(c.hdr, hdr);
  out.insert(out.end(), hdr, hdr + 62);
  out.insert(out.end(), c.palette.begin(), c.palette.end());
  out.insert(out.end(), c.data.begin(), c.data.end());
  return out;
}

std::vector<uint8_t> text(const std::string &s) { return {s.begin(), s.end()}; }

OsdCommand sample_osd()
{
  OsdCommand c;
  c.hdr.cmd = OsdCmdId::SetHdmv;
  c.hdr.wnd = 1;
  c.hdr.w = 30;
  c.hdr.h = 3;
  std::vector<uint8_t> lut(90, 1);
  c.data = encode_hdmv(lut.data(), 30, 3, c.hdr.num_rle);
  c.hdr.datalen = uint32_t(c.data.size());
  c.hdr.has_data = true;
  c.palette = {0, 0, 0, 0, 0xc0, 0x24, 0xfc, 0xff};
  c.hdr.colors = 2;
  c.hdr.has_palette = true;
  return c;
}

} // namespace

TEST(control_lines_and_osd_any_split)
{
  std::vector<uint8_t> stream;
  auto add = [&](const std::vector<uint8_t> &v) { stream.insert(stream.end(), v.begin(), v.end()); };
  add(text("NOVIDEO 0\r\nLIVE 1\r\n"));
  add(osd_bytes(sample_osd()));
  add(text("TRICKSPEED 0\r\n"));
  OsdCommand close;
  close.hdr.cmd = OsdCmdId::Close;
  add(osd_bytes(close));  // OSD command without payload
  add(text("CONFIG END\r\n"));

  // feed with every possible single split point and with 1-byte chunks
  for (size_t split = 0; split <= stream.size(); split += (split < 100 ? 1 : 7)) {
    ControlStreamParser p;
    std::vector<std::string> lines;
    std::vector<OsdCommand> osds;
    p.on_line = [&](const std::string &l) { lines.push_back(l); };
    p.on_osd  = [&](OsdCommand &&c) { osds.push_back(std::move(c)); };
    CHECK(p.feed(stream.data(), split));
    CHECK(p.feed(stream.data() + split, stream.size() - split));
    CHECK_EQ(lines.size(), size_t(4));
    CHECK_EQ(lines[1], std::string("LIVE 1"));
    CHECK_EQ(lines[3], std::string("CONFIG END"));
    CHECK_EQ(osds.size(), size_t(2));
    CHECK_EQ(osds[0].palette.size(), size_t(8));
    CHECK_EQ(osds[0].data.size(), size_t(osds[0].hdr.datalen));
    CHECK_EQ(int(osds[1].hdr.cmd), int(OsdCmdId::Close));
  }

  ControlStreamParser p;
  int n = 0;
  p.on_line = [&](const std::string &) { n++; };
  p.on_osd  = [&](OsdCommand &&) { n++; };
  for (uint8_t b : stream)
    CHECK(p.feed(&b, 1));
  CHECK_EQ(n, 6);
}

TEST(control_accepts_bare_lf)
{
  ControlStreamParser p;
  std::vector<std::string> lines;
  p.on_line = [&](const std::string &l) { lines.push_back(l); };
  auto s = text("A\nB\r\n");
  CHECK(p.feed(s.data(), s.size()));
  CHECK_EQ(lines.size(), size_t(2));
  CHECK_EQ(lines[0], std::string("A"));
}

TEST(control_rejects_bad_osd_header)
{
  ControlStreamParser p;
  auto s = text("OSDCMD\r\n");
  s.push_back(10);  // header size < 60
  CHECK(!p.feed(s.data(), s.size()));
  CHECK(!p.error().empty());
}

TEST(control_fuzz_does_not_crash)
{
  std::mt19937 rng(1);
  for (int i = 0; i < 300; i++) {
    ControlStreamParser p;
    p.on_line = [](const std::string &) {};
    p.on_osd  = [](OsdCommand &&) {};
    std::vector<uint8_t> junk = text("OSDCMD\r\n");
    junk.resize(8 + rng() % 400);
    for (size_t k = 8; k < junk.size(); k++)
      junk[k] = uint8_t(rng());
    p.feed(junk.data(), junk.size());
  }
  CHECK(true);
}

TEST(data_frames_any_split)
{
  std::vector<uint8_t> stream;
  auto frame = [&](uint64_t pos, uint8_t sid, size_t n) {
    uint8_t h[13];
    write_data_header(h, pos, uint32_t(n), sid);
    stream.insert(stream.end(), h, h + 13);
    for (size_t i = 0; i < n; i++)
      stream.push_back(uint8_t(i));
  };
  frame(0, kSidVdr, 376);
  frame(376, kSidVdr, 0);
  frame(~0ull, kSidControl, 20);
  frame(376, kSidVdr, 188 * 7);
  for (size_t split = 0; split <= stream.size(); split += 5) {
    DataStreamParser p;
    std::vector<DataFrame> fr;
    p.on_frame = [&](DataFrame &&f) { fr.push_back(std::move(f)); };
    CHECK(p.feed(stream.data(), split));
    CHECK(p.feed(stream.data() + split, stream.size() - split));
    CHECK_EQ(fr.size(), size_t(4));
    CHECK_EQ(fr[0].payload.size(), size_t(376));
    CHECK_EQ(fr[1].payload.size(), size_t(0));
    CHECK_EQ(int(fr[2].stream), int(kSidControl));
    CHECK_EQ(fr[2].pos, ~0ull);
    CHECK_EQ(fr[3].pos, 376ull);
    CHECK_EQ(int(fr[3].payload[187]), 187);
  }
}

TEST(data_rejects_huge_frame)
{
  DataStreamParser p;
  uint8_t h[13];
  write_data_header(h, 0, 0x7fffffff, 0);
  CHECK(!p.feed(h, 13));
}
