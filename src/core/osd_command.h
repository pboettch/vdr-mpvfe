// SPDX-License-Identifier: GPL-2.0-or-later
//
// OSD commands as sent by vdr-plugin-xineliboutput over the network
// ("OSDCMD\r\n" followed by a serialized osd_command_t, an optional
// palette and optional bitmap data).
//
// Wire layout of the header (all fields big-endian), see
// xineliboutput tools/osd_command.h (rd_osdcmd / hton_osdcmd):
//
//   off size field
//    0   1   size        total header size (>= 60)
//    1   1   cmd         OsdCmdId
//    2   1   wnd         window handle
//    3   1   layer
//    4   8   pts
//   12   4   delay_ms
//   16   2   x
//   18   2   y
//   20   2   w
//   22   2   h
//   24   4   datalen     bytes of bitmap data following the palette
//   28   4   num_rle     number of RLE elements in data
//   32   8   data ptr    != 0 if data follows (pointer value on server)
//   40   4   colors      palette entries
//   44   8   palette ptr != 0 if palette follows
//   52   8   dirty_area  x1,y1,x2,y2 (u16 each)
//   60   1   flags       (optional)
//   61   1   scaling     (optional)
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vdrfe {

enum class OsdCmdId : uint8_t {
  Nop         = 0,
  Size        = 1,
  SetRle      = 2,
  Close       = 5,
  Commit      = 7,
  Flush       = 8,
  VideoWindow = 9,
  SetHdmv     = 10,
  SetLut8     = 11,
  SetArgb     = 12,
  SetArgbRle  = 13,
};

enum OsdFlags : uint8_t {
  OSDFLAG_YUV_CLUT        = 0x01,
  OSDFLAG_REFRESH         = 0x02,
  OSDFLAG_UNSCALED        = 0x04,
  OSDFLAG_UNSCALED_LOWRES = 0x08,
  OSDFLAG_TOP_LAYER       = 0x10,
};

constexpr size_t kOsdHeaderMinSize = 60;

struct OsdRect {
  uint16_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;
};

struct OsdCommandHeader {
  uint8_t  size     = 0;
  OsdCmdId cmd      = OsdCmdId::Nop;
  uint8_t  wnd      = 0;
  uint8_t  layer    = 0;
  int64_t  pts      = 0;
  uint32_t delay_ms = 0;
  uint16_t x = 0, y = 0, w = 0, h = 0;
  uint32_t datalen  = 0;
  uint32_t num_rle  = 0;
  bool     has_data = false;
  uint32_t colors   = 0;
  bool     has_palette = false;
  OsdRect  dirty;
  uint8_t  flags    = 0;
  uint8_t  scaling  = 0;

  // Number of payload bytes (palette + data) that follow the header.
  size_t payload_size() const;
  size_t palette_bytes() const { return has_palette ? size_t(colors) * 4 : 0; }
  size_t data_bytes() const { return (has_data && datalen) ? datalen : 0; }
};

// Parse a header. `n` must be >= p[0]. Returns false if malformed.
bool parse_osd_header(const uint8_t *p, size_t n, OsdCommandHeader &out);

// Serialize a header (used by tests and the mock server). Always writes
// 62 bytes (header incl. flags and scaling); returns the byte count.
size_t write_osd_header(const OsdCommandHeader &h, uint8_t *out62);

struct OsdCommand {
  OsdCommandHeader     hdr;
  std::vector<uint8_t> palette;  // raw 4-byte clut entries
  std::vector<uint8_t> data;     // raw (compressed) bitmap data
};

// Upper bounds to reject garbage before allocating.
constexpr uint32_t kOsdMaxColors  = 256;
constexpr uint32_t kOsdMaxDataLen = 64u * 1024 * 1024;
constexpr uint32_t kOsdMaxPixels  = 4096u * 4096;  // of one bitmap or the OSD; UHD has half

} // namespace vdrfe
