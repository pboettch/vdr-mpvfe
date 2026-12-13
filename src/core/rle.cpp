// SPDX-License-Identifier: GPL-2.0-or-later
#include "rle.h"

#include <algorithm>
#include <cstring>

namespace vdrfe {

namespace {

uint8_t clamp8(int v)
{
  return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v);
}

Argb make_argb(uint8_t a, uint8_t r, uint8_t g, uint8_t b)
{
  return (Argb(a) << 24) | (Argb(r) << 16) | (Argb(g) << 8) | b;
}

} // namespace

std::vector<Argb> palette_to_argb(const uint8_t *raw, size_t colors, bool yuv)
{
  std::vector<Argb> pal(256, 0);
  colors = std::min<size_t>(colors, 256);
  for (size_t i = 0; i < colors; i++) {
    const uint8_t *e = raw + i * 4;
    uint8_t a = e[3];
    if (yuv) {
      int cb = e[0] - 128, cr = e[1] - 128, y = e[2] - 16;
      int c  = 298 * y;
      int r  = (c + 409 * cr + 128) >> 8;
      int g  = (c - 100 * cb - 208 * cr + 128) >> 8;
      int b  = (c + 516 * cb + 128) >> 8;
      pal[i] = make_argb(a, clamp8(r), clamp8(g), clamp8(b));
    } else {
      pal[i] = make_argb(a, e[2], e[0], e[1]);
    }
  }
  return pal;
}

bool decode_net_rle(const uint8_t *data, size_t len, uint32_t num_rle,
                    const std::vector<Argb> &pal, int w, int h, ArgbImage &out)
{
  out = ArgbImage(w, h);
  if (w <= 0 || h <= 0 || pal.size() < 256)
    return false;
  const uint8_t *p = data, *end = data + len;
  size_t pos = 0, total = size_t(w) * h;
  for (uint32_t i = 0; i < num_rle; i++) {
    if (p >= end)
      return false;
    uint32_t run = *p++;
    if (run & 0x80) {
      if (p >= end)
        return false;
      run = ((run & 0x7f) << 8) | *p++;
    }
    if (p >= end)
      return false;
    Argb c = pal[*p++];
    size_t n = std::min<size_t>(run, total - pos);
    std::fill_n(out.px.begin() + pos, n, c);
    pos += n;
    if (pos >= total)
      return true;
  }
  return true;
}

bool decode_hdmv(const uint8_t *data, size_t len, const std::vector<Argb> &pal,
                 int w, int h, ArgbImage &out)
{
  out = ArgbImage(w, h);
  if (w <= 0 || h <= 0 || pal.size() < 256)
    return false;
  const uint8_t *p = data, *end = data + len;
  int x = 0, y = 0;
  while (y < h) {
    if (p >= end)
      return false;
    unsigned byte = *p++;
    unsigned color, run;
    if (byte) {
      color = byte;
      run   = 1;
    } else {
      if (p >= end)
        return false;
      byte = *p++;
      run  = byte & 0x3f;
      if (byte & 0x40) {
        if (p >= end)
          return false;
        run = (run << 8) | *p++;
      }
      if (byte & 0x80) {
        if (p >= end)
          return false;
        color = *p++;
      } else {
        color = 0;
      }
      if (run == 0) {
        // end of line: rest of the line stays transparent
        x = 0;
        y++;
        continue;
      }
    }
    if (x + int(run) > w)
      return false;
    std::fill_n(out.px.begin() + size_t(y) * w + x, run, pal[color]);
    x += int(run);
  }
  return true;
}

bool decode_argb_rle(const uint8_t *data, size_t len, uint32_t num_rle,
                     int w, int h, ArgbImage &out)
{
  out = ArgbImage(w, h);
  if (w <= 0 || h <= 0)
    return false;
  const uint8_t *p = data, *end = data + len;
  uint32_t count = 0;
  int x = 0, y = 0;

  auto read_len = [&](uint32_t &l) -> bool {
    if (p >= end)
      return false;
    uint8_t b = *p++;
    l = b & 0x3f;
    if (b & 0x40) {
      if (p >= end)
        return false;
      l = (l << 8) | *p++;
    }
    return true;
  };
  auto read_color = [&](Argb &c) -> bool {
    if (end - p < 4)
      return false;
    c = (Argb(p[0]) << 24) | (Argb(p[1]) << 16) | (Argb(p[2]) << 8) | p[3];
    p += 4;
    return true;
  };

  while (y < h) {
    if (p >= end || count >= num_rle)
      return false;
    count++;
    if (*p) {
      // plain pixel
      Argb c;
      if (x >= w || !read_color(c))
        return false;
      out.at(x++, y) = c;
      continue;
    }
    p++;  // marker
    if (p >= end)
      return false;
    bool colored = (*p & 0x80) != 0;
    uint32_t run;
    if (!read_len(run))
      return false;
    if (!colored) {
      if (run == 0) {
        x = 0;
        y++;
        continue;
      }
      if (x + int(run) > w)
        return false;
      x += int(run);  // transparent, already zero
    } else {
      Argb c;
      if (!read_color(c) || x + int(run) > w)
        return false;
      std::fill_n(out.px.begin() + size_t(y) * w + x, run, c);
      x += int(run);
    }
  }
  return true;
}

bool decode_lut8(const uint8_t *data, size_t len, const std::vector<Argb> &pal,
                 int w, int h, ArgbImage &out)
{
  out = ArgbImage(w, h);
  if (w <= 0 || h <= 0 || pal.size() < 256 || len < size_t(w) * h)
    return false;
  for (size_t i = 0; i < out.px.size(); i++)
    out.px[i] = pal[data[i]];
  return true;
}

bool decode_argb_raw(const uint8_t *data, size_t len, int w, int h, ArgbImage &out)
{
  out = ArgbImage(w, h);
  if (w <= 0 || h <= 0 || len < size_t(w) * h * 4)
    return false;
  for (size_t i = 0; i < out.px.size(); i++) {
    const uint8_t *e = data + i * 4;  // little endian uint32 0xAARRGGBB
    out.px[i] = Argb(e[0]) | (Argb(e[1]) << 8) | (Argb(e[2]) << 16) | (Argb(e[3]) << 24);
  }
  return true;
}

// ---------------------------------------------------------------- encoders

std::vector<uint8_t> encode_net_rle(const uint8_t *lut8, int w, int h, uint32_t &num_rle)
{
  std::vector<uint8_t> o;
  num_rle = 0;
  size_t total = size_t(w) * h, i = 0;
  while (i < total) {
    uint8_t c = lut8[i];
    size_t run = 1;
    while (i + run < total && lut8[i + run] == c && run < 0x7fff)
      run++;
    if (run >= 0x80) {
      o.push_back(uint8_t((run >> 8) | 0x80));
      o.push_back(uint8_t(run & 0xff));
    } else {
      o.push_back(uint8_t(run));
    }
    o.push_back(c);
    num_rle++;
    i += run;
  }
  return o;
}

namespace {

void put_hdmv(std::vector<uint8_t> &o, unsigned color, unsigned len)
{
  if (color && len < 4) {
    for (unsigned i = 0; i < len; i++)
      o.push_back(uint8_t(color));
    return;
  }
  o.push_back(0);
  uint8_t flag = color ? 0x80 : 0;
  if (len < 64) {
    o.push_back(uint8_t(flag | len));
  } else {
    o.push_back(uint8_t(flag | 0x40 | ((len >> 8) & 0x3f)));
    o.push_back(uint8_t(len & 0xff));
  }
  if (color)
    o.push_back(uint8_t(color));
}

void put_len(std::vector<uint8_t> &o, uint8_t flag, uint32_t len)
{
  if (len < 64) {
    o.push_back(uint8_t(flag | len));
  } else {
    o.push_back(uint8_t(flag | 0x40 | ((len >> 8) & 0x3f)));
    o.push_back(uint8_t(len & 0xff));
  }
}

void put_argb(std::vector<uint8_t> &o, Argb c)
{
  o.push_back(uint8_t(c >> 24));
  o.push_back(uint8_t(c >> 16));
  o.push_back(uint8_t(c >> 8));
  o.push_back(uint8_t(c));
}

void put_argb_rle(std::vector<uint8_t> &o, Argb color, uint32_t len)
{
  // (mirrors write_rle_argb() of xineliboutput)
  if (len == 1 && (color >> 24)) {
    put_argb(o, color);  // first byte (alpha) != 0 -> plain pixel
    return;
  }
  o.push_back(0);
  if (!(color >> 24)) {
    put_len(o, 0, len);  // transparent run (len 0 = end of line)
  } else {
    put_len(o, 0x80, len);
    put_argb(o, color);
  }
}

} // namespace

std::vector<uint8_t> encode_hdmv(const uint8_t *lut8, int w, int h, uint32_t &num_rle)
{
  std::vector<uint8_t> o;
  num_rle = 0;
  for (int y = 0; y < h; y++) {
    const uint8_t *row = lut8 + size_t(y) * w;
    unsigned color = row[0], len = 1;
    for (int x = 1; x < w; x++) {
      if (row[x] == color && len < 0x3fff) {
        len++;
      } else {
        put_hdmv(o, color, len);
        num_rle++;
        color = row[x];
        len   = 1;
      }
    }
    put_hdmv(o, color, len);
    num_rle++;
    put_hdmv(o, 0, 0);
    num_rle++;
  }
  return o;
}

std::vector<uint8_t> encode_argb_rle(const Argb *argb, int w, int h, uint32_t &num_rle)
{
  std::vector<uint8_t> o;
  num_rle = 0;
  for (int y = 0; y < h; y++) {
    const Argb *row = argb + size_t(y) * w;
    Argb color = row[0];
    uint32_t len = 1;
    for (int x = 1; x < w; x++) {
      bool same = row[x] == color || !((row[x] | color) >> 24);
      if (same && len < 0x3fff) {
        len++;
      } else {
        put_argb_rle(o, color, len);
        num_rle++;
        color = row[x];
        len   = 1;
      }
    }
    if (color >> 24) {
      put_argb_rle(o, color, len);
      num_rle++;
    }
    put_argb_rle(o, 0, 0);
    num_rle++;
  }
  return o;
}

} // namespace vdrfe
