// SPDX-License-Identifier: GPL-2.0-or-later
#include "osd_command.h"

#include "byteio.h"

#include <cstring>

namespace vdrfe {

size_t OsdCommandHeader::payload_size() const
{
  return palette_bytes() + data_bytes();
}

bool parse_osd_header(const uint8_t *p, size_t n, OsdCommandHeader &out)
{
  if (n < 1 || p[0] < kOsdHeaderMinSize || n < p[0])
    return false;

  OsdCommandHeader h;
  h.size     = p[0];
  h.cmd      = static_cast<OsdCmdId>(p[1]);
  h.wnd      = p[2];
  h.layer    = p[3];
  h.pts      = static_cast<int64_t>(rd_be64(p + 4));
  h.delay_ms = rd_be32(p + 12);
  h.x        = rd_be16(p + 16);
  h.y        = rd_be16(p + 18);
  h.w        = rd_be16(p + 20);
  h.h        = rd_be16(p + 22);
  h.datalen  = rd_be32(p + 24);
  h.num_rle  = rd_be32(p + 28);
  h.has_data = rd_be64(p + 32) != 0;
  h.colors   = rd_be32(p + 40);
  h.has_palette = rd_be64(p + 44) != 0 && h.colors > 0;
  h.dirty.x1 = rd_be16(p + 52);
  h.dirty.y1 = rd_be16(p + 54);
  h.dirty.x2 = rd_be16(p + 56);
  h.dirty.y2 = rd_be16(p + 58);
  if (h.size > 60)
    h.flags = p[60];
  if (h.size > 61)
    h.scaling = p[61];

  if (h.has_palette && h.colors > kOsdMaxColors)
    return false;
  if (h.has_data && h.datalen > kOsdMaxDataLen)
    return false;
  if (uint32_t(h.w) * h.h > kOsdMaxPixels)
    return false;

  out = h;
  return true;
}

size_t write_osd_header(const OsdCommandHeader &h, uint8_t *o)
{
  std::memset(o, 0, 62);
  o[0] = 62;
  o[1] = static_cast<uint8_t>(h.cmd);
  o[2] = h.wnd;
  o[3] = h.layer;
  wr_be64(o + 4, static_cast<uint64_t>(h.pts));
  wr_be32(o + 12, h.delay_ms);
  wr_be16(o + 16, h.x);
  wr_be16(o + 18, h.y);
  wr_be16(o + 20, h.w);
  wr_be16(o + 22, h.h);
  wr_be32(o + 24, h.datalen);
  wr_be32(o + 28, h.num_rle);
  wr_be64(o + 32, h.has_data ? 1 : 0);
  wr_be32(o + 40, h.colors);
  wr_be64(o + 44, h.has_palette ? 1 : 0);
  wr_be16(o + 52, h.dirty.x1);
  wr_be16(o + 54, h.dirty.y1);
  wr_be16(o + 56, h.dirty.x2);
  wr_be16(o + 58, h.dirty.y2);
  o[60] = h.flags;
  o[61] = h.scaling;
  return 62;
}

} // namespace vdrfe
