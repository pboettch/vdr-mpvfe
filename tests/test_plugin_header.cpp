// SPDX-License-Identifier: GPL-2.0-or-later
// PAT/PMT kept by the server plugin (plugin/stream_header.h).
#include "minitest.h"
#include "stream_header.h"

using namespace mpvfe;

namespace {

std::vector<uint8_t> packet(int pid, bool start, uint8_t fill)
{
  std::vector<uint8_t> p(StreamHeader::kPacket, fill);
  p[0] = 0x47;
  p[1] = uint8_t((start ? 0x40 : 0) | (pid >> 8));
  p[2] = uint8_t(pid);
  return p;
}

std::vector<uint8_t> join(std::initializer_list<std::vector<uint8_t>> l)
{
  std::vector<uint8_t> out;
  for (auto &p : l)
    out.insert(out.end(), p.begin(), p.end());
  return out;
}

} // namespace

TEST(plugin_header_keeps_the_last_pat_and_pmt)
{
  StreamHeader h;
  auto pat = packet(0, true, 1), pat2 = packet(0, true, 2);
  auto pmt = packet(0x84, true, 3), more = packet(0x84, false, 4);
  h.pat(pat.data());
  h.pmt(pmt.data());
  h.pmt(more.data());
  CHECK(h.data() == join({pat, pmt, more}));
  h.pat(pat2.data());
  CHECK(h.data() == pat2);
  h.pmt(pmt.data());
  CHECK(h.data() == join({pat2, pmt}));
  h.clear();
  CHECK(h.data().empty());
}

TEST(plugin_header_does_not_grow_without_a_pat)
{
  StreamHeader h;
  auto pat = packet(0, true, 1);
  auto more = packet(0x84, false, 4), other = packet(0x90, true, 5);
  h.pat(pat.data());
  h.pmt(other.data());
  for (int i = 0; i < 1000; i++) {  // the PMT repeats, the PAT does not
    h.pmt(packet(0x84, true, uint8_t(i)).data());
    h.pmt(more.data());
  }
  CHECK(h.data() == join({pat, other, packet(0x84, true, uint8_t(999)), more}));
  for (int i = 0; i < 1000; i++)  // no start at all
    h.pmt(more.data());
  CHECK_EQ(h.data().size(), StreamHeader::kMaxPackets * StreamHeader::kPacket);
}
