// SPDX-License-Identifier: GPL-2.0-or-later
//
// Decoders (and encoders, for tests and the mock server) for the OSD bitmap
// formats used by vdr-plugin-xineliboutput on the network:
//
//  * "net RLE"  (OSD_Set_RLE):   [len: 1 or 2 bytes][color index: 1 byte]
//                                 len >= 0x80 is sent as 15 bit, MSB set
//                                 runs fill the bitmap in raster order
//  * HDMV PG    (OSD_Set_HDMV):  Blu-ray presentation-graphics RLE of a
//                                 LUT8 image, with end-of-line markers
//  * ARGB RLE   (OSD_Set_ARGBRLE): 32-bit runs with end-of-line markers
//  * LUT8       (OSD_Set_LUT8):  uncompressed palette indices
//  * ARGB       (OSD_Set_ARGB):  uncompressed 32-bit pixels (server byte
//                                 order, little endian on all practical hosts)
//
// The formats follow xineliboutput's tools/rle.c (GPL-2.0-or-later,
// Copyright Petri Hintukainen); this is an independent re-implementation
// that decodes directly to ARGB pixels and validates its input.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vdrfe {

// 0xAARRGGBB, straight (non-premultiplied) alpha.
using Argb = uint32_t;

struct ArgbImage {
  int w = 0;
  int h = 0;
  std::vector<Argb> px;

  ArgbImage() = default;
  ArgbImage(int w_, int h_, Argb fill = 0) : w(w_), h(h_), px(size_t(w_) * h_, fill) {}
  Argb  at(int x, int y) const { return px[size_t(y) * w + x]; }
  Argb &at(int x, int y) { return px[size_t(y) * w + x]; }
};

// Convert a raw xineliboutput palette (4 bytes per entry) to 256 ARGB
// entries. Unused entries are fully transparent.
//   RGB palette byte order: g, b, r, alpha
//   YUV palette byte order: cb, cr, y, alpha   (BT.601, limited range)
std::vector<Argb> palette_to_argb(const uint8_t *raw, size_t colors, bool yuv);

// All decoders write a w x h image into `out`; they return false on
// malformed input (the image may then be partially filled).
bool decode_net_rle(const uint8_t *data, size_t len, uint32_t num_rle,
                    const std::vector<Argb> &pal, int w, int h, ArgbImage &out);
bool decode_hdmv(const uint8_t *data, size_t len, const std::vector<Argb> &pal,
                 int w, int h, ArgbImage &out);
bool decode_argb_rle(const uint8_t *data, size_t len, uint32_t num_rle,
                     int w, int h, ArgbImage &out);
bool decode_lut8(const uint8_t *data, size_t len, const std::vector<Argb> &pal,
                 int w, int h, ArgbImage &out);
bool decode_argb_raw(const uint8_t *data, size_t len, int w, int h, ArgbImage &out);

// Encoders (match the server side). `num_rle` receives the element count.
std::vector<uint8_t> encode_net_rle(const uint8_t *lut8, int w, int h, uint32_t &num_rle);
std::vector<uint8_t> encode_hdmv(const uint8_t *lut8, int w, int h, uint32_t &num_rle);
std::vector<uint8_t> encode_argb_rle(const Argb *argb, int w, int h, uint32_t &num_rle);

} // namespace vdrfe
