// SPDX-License-Identifier: GPL-2.0-or-later
#include "h264_renumber.h"

namespace vdrfe {

namespace {

constexpr size_t kMaxHeader = 384;  // escaped bytes collected per NAL unit

class BitReader {
public:
  explicit BitReader(const std::vector<uint8_t> &b) : b_(b) {}
  bool ok() const { return !overrun_; }
  size_t pos() const { return pos_; }
  uint32_t u(int n)
  {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
      if (pos_ >= b_.size() * 8) {
        overrun_ = true;
        return 0;
      }
      v = (v << 1) | ((b_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1);
      pos_++;
    }
    return v;
  }
  uint32_t ue()
  {
    int zeros = 0;
    while (u(1) == 0) {
      if (overrun_ || ++zeros > 31) {
        overrun_ = true;
        return 0;
      }
    }
    return ((1u << zeros) - 1) + u(zeros);
  }
  int32_t se()
  {
    uint32_t k = ue();
    return (k & 1) ? int32_t((k + 1) / 2) : -int32_t(k / 2);
  }

private:
  const std::vector<uint8_t> &b_;
  size_t pos_ = 0;
  bool overrun_ = false;
};

void put_bits(std::vector<uint8_t> &b, size_t pos, int n, uint32_t v)
{
  for (int i = 0; i < n; i++, pos++) {
    uint8_t mask = uint8_t(0x80 >> (pos & 7));
    if ((v >> (n - 1 - i)) & 1)
      b[pos >> 3] |= mask;
    else
      b[pos >> 3] &= uint8_t(~mask);
  }
}

bool is_high_profile(uint32_t p)
{
  switch (p) {
  case 100: case 110: case 122: case 244: case 44: case 83: case 86:
  case 118: case 128: case 138: case 139: case 134: case 135:
    return true;
  default:
    return false;
  }
}

} // namespace

void H264Renumber::reset()
{
  pic_ = -1;
  cur_fn_ = -1;
  first_lsb_ = 0;
  first_bottom_ = false;
}

void H264Renumber::process(const std::vector<Segment> &segs)
{
  // Find start codes across segment boundaries, then collect up to
  // kMaxHeader escaped bytes of every NAL unit.
  struct Pos { size_t seg, off; };
  std::vector<Pos> starts;
  int zeros = 0;
  for (size_t s = 0; s < segs.size(); s++) {
    for (size_t i = 0; i < segs[s].second; i++) {
      uint8_t c = segs[s].first[i];
      if (c == 1 && zeros >= 2) {
        // NAL starts at the next byte
        size_t ns = s, ni = i + 1;
        while (ns < segs.size() && ni >= segs[ns].second) {
          ni -= segs[ns].second;
          ns++;
        }
        if (ns < segs.size())
          starts.push_back({ns, ni});
      }
      zeros = c == 0 ? zeros + 1 : 0;
    }
  }
  std::vector<uint8_t *> esc;
  for (const Pos &p : starts) {
    esc.clear();
    size_t s = p.seg, i = p.off;
    int z = 0;
    while (s < segs.size() && esc.size() < kMaxHeader) {
      if (i >= segs[s].second) {
        s++;
        i = 0;
        continue;
      }
      uint8_t *b = segs[s].first + i;
      if (*b == 1 && z >= 2) {  // next start code: drop its zeros
        while (!esc.empty() && *esc.back() == 0)
          esc.pop_back();
        break;
      }
      z = *b == 0 ? z + 1 : 0;
      esc.push_back(b);
      i++;
    }
    if (!esc.empty())
      handle_nal(esc);
  }
}

void H264Renumber::handle_nal(const std::vector<uint8_t *> &esc)
{
  int type = *esc[0] & 0x1f;
  if (type != 1 && type != 5 && type != 7 && type != 8)
    return;
  if (type == 1 || type == 5) {
    rewrite_slice(type, esc);
    return;
  }
  std::vector<uint8_t> rbsp;
  int z = 0;
  for (size_t i = 1; i < esc.size(); i++) {
    uint8_t c = *esc[i];
    if (z >= 2 && c == 3) {
      z = 0;
      continue;
    }
    rbsp.push_back(c);
    z = c == 0 ? z + 1 : 0;
  }
  if (type == 7)
    parse_sps(rbsp);
  else
    parse_pps(rbsp);
}

bool H264Renumber::parse_sps(const std::vector<uint8_t> &rbsp)
{
  BitReader b(rbsp);
  uint32_t profile = b.u(8);
  b.u(16);  // constraint flags, level
  uint32_t id = b.ue();
  if (!b.ok() || id >= 32)
    return false;
  Sps s;
  if (is_high_profile(profile)) {
    uint32_t chroma = b.ue();
    if (chroma == 3)
      s.separate_colour_plane = b.u(1);
    b.ue();  // bit depth luma
    b.ue();  // bit depth chroma
    b.u(1);  // qpprime_y_zero_transform_bypass
    if (b.u(1)) {  // seq_scaling_matrix_present
      int lists = chroma == 3 ? 12 : 8;
      for (int l = 0; l < lists && b.ok(); l++) {
        if (!b.u(1))
          continue;
        int size = l < 6 ? 16 : 64, last = 8, next = 8;
        for (int j = 0; j < size && b.ok(); j++) {
          if (next != 0) {
            int32_t step = b.se();
            if (step < -128 || step > 127)
              return false;
            next = (last + step + 256) % 256;
          }
          last = next == 0 ? last : next;
        }
      }
    }
  }
  uint32_t fn_bits = b.ue(), poc_type = b.ue();  // the former minus 4
  if (fn_bits > 12 || poc_type > 2)
    return false;
  s.log2_max_frame_num = int(fn_bits) + 4;
  s.poc_type = int(poc_type);
  if (s.poc_type == 0) {
    uint32_t lsb_bits = b.ue();
    if (lsb_bits > 12)
      return false;
    s.log2_max_poc_lsb = int(lsb_bits) + 4;
  } else if (s.poc_type == 1) {
    b.u(1);
    b.se();
    b.se();
    uint32_t n = b.ue();
    for (uint32_t k = 0; k < n && k < 256 && b.ok(); k++)
      b.se();
  }
  b.ue();  // max_num_ref_frames
  b.u(1);  // gaps_in_frame_num_allowed
  b.ue();  // width
  b.ue();  // height
  s.frame_mbs_only = b.u(1);
  if (!b.ok())
    return false;
  s.valid = true;
  sps_[id] = s;
  return true;
}

bool H264Renumber::parse_pps(const std::vector<uint8_t> &rbsp)
{
  BitReader b(rbsp);
  uint32_t id  = b.ue();
  uint32_t sid = b.ue();
  if (!b.ok() || id >= 256 || sid >= 32)
    return false;
  pps_[id].valid  = true;
  pps_[id].sps_id = int(sid);
  return true;
}

void H264Renumber::rewrite_slice(int nal_type, const std::vector<uint8_t *> &esc)
{
  // unescape, remembering where every RBSP byte lives
  std::vector<uint8_t>   rbsp;
  std::vector<uint8_t *> where;
  int z = 0;
  for (size_t i = 1; i < esc.size(); i++) {
    uint8_t c = *esc[i];
    if (z >= 2 && c == 3) {
      z = 0;
      continue;
    }
    rbsp.push_back(c);
    where.push_back(esc[i]);
    z = c == 0 ? z + 1 : 0;
  }

  BitReader b(rbsp);
  uint32_t first_mb = b.ue();
  b.ue();  // slice_type
  uint32_t pps_id = b.ue();
  if (!b.ok() || pps_id >= 256 || !pps_[pps_id].valid)
    return;
  const Sps &s = sps_[pps_[pps_id].sps_id];
  if (!s.valid)
    return;
  if (s.separate_colour_plane)
    b.u(2);
  size_t fn_pos = b.pos();
  int fn = int(b.u(s.log2_max_frame_num));
  bool bottom = false;
  if (!s.frame_mbs_only && b.u(1))  // field_pic_flag
    bottom = b.u(1);
  if (nal_type == 5)
    b.ue();  // idr_pic_id
  size_t poc_pos = b.pos();
  int lsb = s.poc_type == 0 ? int(b.u(s.log2_max_poc_lsb)) : 0;
  if (!b.ok())
    return;

  // a new picture: other frame_num, or the first field's parity again
  if (fn != cur_fn_ || (first_mb == 0 && bottom == first_bottom_)) {
    pic_++;
    cur_fn_       = fn;
    first_lsb_    = lsb;
    first_bottom_ = bottom;
  }

  const std::vector<uint8_t> orig = rbsp;
  uint32_t max_fn = 1u << s.log2_max_frame_num;
  put_bits(rbsp, fn_pos, s.log2_max_frame_num, uint32_t(pic_ % max_fn));
  if (s.poc_type == 0) {
    int64_t max_lsb = int64_t(1) << s.log2_max_poc_lsb;
    int64_t step = max_lsb / 4 < 8 ? max_lsb / 4 : 8;
    int64_t v = (pic_ * step + (lsb - first_lsb_)) % max_lsb;
    if (v < 0)
      v += max_lsb;
    put_bits(rbsp, poc_pos, s.log2_max_poc_lsb, uint32_t(v));
  }

  size_t last = (poc_pos + 32) / 8 + 1;  // bytes that may have changed
  if (last > rbsp.size())
    last = rbsp.size();
  for (size_t i = 0; i < last; i++)
    *where[i] = rbsp[i];

  // The escaped bytes must still decode to the same RBSP: no new start
  // code / emulation pattern, and every emulation byte still needed.
  bool ok = true;
  size_t check_end = esc.size();
  for (size_t i = 0; i < esc.size(); i++)
    if (where.size() > last && esc[i] == where[last]) {
      check_end = i + 3 < esc.size() ? i + 3 : esc.size();
      break;
    }
  int zz = 0;
  size_t ri = 0;
  for (size_t i = 1; i < check_end && ok; i++) {
    uint8_t c = *esc[i];
    bool is_emul = !(ri < where.size() && where[ri] == esc[i]);
    if (is_emul) {
      ok = zz >= 2 && c == 3;
      zz = 0;
      continue;
    }
    ri++;
    if (zz >= 2 && c <= 3)
      ok = false;
    zz = c == 0 ? zz + 1 : 0;
  }
  if (!ok) {
    for (size_t i = 0; i < last; i++)
      *where[i] = orig[i];
    skipped_++;
    return;
  }
  rewritten_++;
}

} // namespace vdrfe
