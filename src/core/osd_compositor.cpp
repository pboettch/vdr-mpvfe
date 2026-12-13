// SPDX-License-Identifier: GPL-2.0-or-later
#include "osd_compositor.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace vdrfe {

namespace {

bool decode_window(const OsdCommand &c, ArgbImage &img, std::string *error)
{
  const auto &h = c.hdr;
  const uint8_t *d = c.data.data();
  size_t n = c.data.size();
  std::vector<Argb> pal;
  if (h.cmd == OsdCmdId::SetRle || h.cmd == OsdCmdId::SetHdmv || h.cmd == OsdCmdId::SetLut8)
    pal = palette_to_argb(c.palette.data(), c.palette.size() / 4,
                          (h.flags & OSDFLAG_YUV_CLUT) != 0);
  bool ok = false;
  switch (h.cmd) {
  case OsdCmdId::SetRle:     ok = decode_net_rle(d, n, h.num_rle, pal, h.w, h.h, img); break;
  case OsdCmdId::SetHdmv:    ok = decode_hdmv(d, n, pal, h.w, h.h, img); break;
  case OsdCmdId::SetLut8:    ok = decode_lut8(d, n, pal, h.w, h.h, img); break;
  case OsdCmdId::SetArgbRle: ok = decode_argb_rle(d, n, h.num_rle, h.w, h.h, img); break;
  case OsdCmdId::SetArgb:    ok = decode_argb_raw(d, n, h.w, h.h, img); break;
  default: break;
  }
  if (!ok && error)
    *error = "OSD bitmap decode failed (cmd " + std::to_string(int(h.cmd)) + ", " +
             std::to_string(h.w) + "x" + std::to_string(h.h) + ")";
  return ok;
}

inline uint32_t blend_over(uint32_t dst, uint32_t src)
{
  uint32_t sa = src >> 24;
  if (sa == 255 || (dst >> 24) == 0)
    return src;
  if (sa == 0)
    return dst;
  // straight alpha "over"
  float as = sa / 255.f, ad = (dst >> 24) / 255.f;
  float ao = as + ad * (1.f - as);
  auto ch = [&](int shift) {
    float cs = ((src >> shift) & 0xff), cd = ((dst >> shift) & 0xff);
    float co = (cs * as + cd * ad * (1.f - as)) / ao;
    return uint32_t(std::lround(std::min(255.f, co)));
  };
  return (uint32_t(std::lround(ao * 255.f)) << 24) | (ch(16) << 16) | (ch(8) << 8) | ch(0);
}

} // namespace

bool OsdCompositor::apply(const OsdCommand &c, std::string *error)
{
  const auto &h = c.hdr;
  switch (h.cmd) {
  case OsdCmdId::Nop:
    return false;

  case OsdCmdId::Size: {
    auto it = windows_.find(h.wnd);
    if (it != windows_.end() && it->second.canvas)
      it->second.canvas_reset = true;
    if (h.w > 0 && h.h > 0 && (h.w != width_ || h.h != height_)) {
      width_  = h.w;
      height_ = h.h;
      return true;
    }
    return false;
  }

  case OsdCmdId::Close:
    if (h.flags & OSDFLAG_REFRESH)
      return false;
    return windows_.erase(h.wnd) > 0;

  case OsdCmdId::Commit:
  case OsdCmdId::Flush:
    return true;

  case OsdCmdId::VideoWindow:
    video_window_ = {h.x, h.y, h.w, h.h};
    return false;

  case OsdCmdId::SetRle:
  case OsdCmdId::SetHdmv:
  case OsdCmdId::SetLut8:
  case OsdCmdId::SetArgb:
  case OsdCmdId::SetArgbRle: {
    if (h.wnd >= 64) {
      if (error)
        *error = "OSD window handle out of range";
      return false;
    }
    bool argb = h.cmd == OsdCmdId::SetArgb || h.cmd == OsdCmdId::SetArgbRle;
    if (argb && c.hdr.has_data && !c.data.empty())
      return paint_argb(c, error);
    Window win;
    if (!c.hdr.has_data || c.data.empty()) {
      // refresh without bitmap: keep pixels, update placement
      auto it = windows_.find(h.wnd);
      if (it == windows_.end())
        return false;
      win = it->second;
      if (win.canvas) {  // canvas stays where it is
        win.layer = h.layer;
        win.flags = h.flags;
        windows_[h.wnd] = std::move(win);
        return true;
      }
    } else if (!decode_window(c, win.img, error)) {
      return false;
    }
    win.x     = h.x;
    win.y     = h.y;
    win.layer = h.layer;
    win.flags = h.flags;
    windows_[h.wnd] = std::move(win);
    return true;
  }
  }
  if (error)
    *error = "unknown OSD command " + std::to_string(int(h.cmd));
  return false;
}

bool OsdCompositor::paint_argb(const OsdCommand &c, std::string *error)
{
  const auto &h = c.hdr;
  ArgbImage rect;
  if (!decode_window(c, rect, error))
    return false;
  Window &win = windows_[h.wnd];
  if (!win.canvas || win.canvas_reset || win.img.w != width_ || win.img.h != height_) {
    win.img          = ArgbImage(width_, height_);  // transparent
    win.canvas       = true;
    win.canvas_reset = false;
    win.px1 = win.py1 = win.px2 = win.py2 = 0;
  }
  int x1 = std::max(0, int(h.x)), y1 = std::max(0, int(h.y));
  int x2 = std::min(win.img.w, h.x + rect.w), y2 = std::min(win.img.h, h.y + rect.h);
  if (x2 > x1 && y2 > y1) {
    if (win.px2 <= win.px1) {
      win.px1 = x1; win.py1 = y1; win.px2 = x2; win.py2 = y2;
    } else {
      win.px1 = std::min(win.px1, x1); win.py1 = std::min(win.py1, y1);
      win.px2 = std::max(win.px2, x2); win.py2 = std::max(win.py2, y2);
    }
  }
  win.x     = 0;
  win.y     = 0;
  win.layer = h.layer;
  win.flags = h.flags;
  for (int y = 0; y < rect.h; y++) {
    int cy = h.y + y;
    if (cy < 0 || cy >= win.img.h)
      continue;
    for (int x = 0; x < rect.w; x++) {
      int cx = h.x + x;
      if (cx >= 0 && cx < win.img.w)
        win.img.at(cx, cy) = rect.at(x, y);  // replace, not blend
    }
  }
  return true;
}

void OsdCompositor::clear()
{
  windows_.clear();
  video_window_ = {};
}

bool OsdCompositor::bounds(int &bx, int &by, int &bw, int &bh) const
{
  int x1 = width_, y1 = height_, x2 = 0, y2 = 0;
  for (const auto &kv : windows_) {
    const auto &w = kv.second;
    if (w.canvas) {
      if (w.px2 <= w.px1)
        continue;
      x1 = std::min(x1, w.px1);
      y1 = std::min(y1, w.py1);
      x2 = std::max(x2, std::min(width_, w.px2));
      y2 = std::max(y2, std::min(height_, w.py2));
      continue;
    }
    x1 = std::min(x1, std::max(0, w.x));
    y1 = std::min(y1, std::max(0, w.y));
    x2 = std::max(x2, std::min(width_, w.x + w.img.w));
    y2 = std::max(y2, std::min(height_, w.y + w.img.h));
  }
  if (x2 <= x1 || y2 <= y1)
    return false;
  bx = x1;
  by = y1;
  bw = x2 - x1;
  bh = y2 - y1;
  return true;
}

ArgbImage OsdCompositor::compose() const
{
  ArgbImage canvas(width_, height_);
  std::vector<std::pair<std::pair<int, int>, const Window *>> order;
  for (const auto &kv : windows_)
    order.push_back({{kv.second.layer, kv.first}, &kv.second});
  std::sort(order.begin(), order.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  for (const auto &o : order) {
    const Window &w = *o.second;
    for (int y = 0; y < w.img.h; y++) {
      int cy = w.y + y;
      if (cy < 0 || cy >= height_)
        continue;
      for (int x = 0; x < w.img.w; x++) {
        int cx = w.x + x;
        if (cx < 0 || cx >= width_)
          continue;
        uint32_t s = w.img.at(x, y);
        uint32_t &d = canvas.at(cx, cy);
        d = blend_over(d, s);
      }
    }
  }
  return canvas;
}

void scale_to_premultiplied_bgra(const ArgbImage &src, int sx, int sy, int sw, int sh,
                                 int dw, int dh, uint8_t *dst, size_t stride)
{
  if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
    return;

  // premultiply the source region once (float, 4 channels: b g r a)
  std::vector<float> pm(size_t(sw) * sh * 4);
  for (int y = 0; y < sh; y++)
    for (int x = 0; x < sw; x++) {
      uint32_t p = src.at(sx + x, sy + y);
      float a = (p >> 24) / 255.f;
      float *o = &pm[(size_t(y) * sw + x) * 4];
      o[0] = (p & 0xff) * a;
      o[1] = ((p >> 8) & 0xff) * a;
      o[2] = ((p >> 16) & 0xff) * a;
      o[3] = float(p >> 24);
    }

  const bool identity = (sw == dw && sh == dh);
  const float fx = float(sw) / dw, fy = float(sh) / dh;

  for (int y = 0; y < dh; y++) {
    uint8_t *row = dst + size_t(y) * stride;
    for (int x = 0; x < dw; x++) {
      float acc[4] = {0, 0, 0, 0};
      if (identity) {
        const float *s = &pm[(size_t(y) * sw + x) * 4];
        for (int c = 0; c < 4; c++)
          acc[c] = s[c];
      } else if (fx > 1.f || fy > 1.f) {
        // box filter for downscaling
        float x0 = x * fx, x1 = (x + 1) * fx, y0 = y * fy, y1 = (y + 1) * fy;
        int ix0 = int(x0), ix1 = std::min(sw, int(std::ceil(x1)));
        int iy0 = int(y0), iy1 = std::min(sh, int(std::ceil(y1)));
        float wsum = 0;
        for (int yy = iy0; yy < iy1; yy++) {
          float wy = std::min<float>(y1, yy + 1) - std::max<float>(y0, yy);
          for (int xx = ix0; xx < ix1; xx++) {
            float wx = std::min<float>(x1, xx + 1) - std::max<float>(x0, xx);
            float wgt = wx * wy;
            const float *s = &pm[(size_t(yy) * sw + xx) * 4];
            for (int c = 0; c < 4; c++)
              acc[c] += s[c] * wgt;
            wsum += wgt;
          }
        }
        if (wsum > 0)
          for (int c = 0; c < 4; c++)
            acc[c] /= wsum;
      } else {
        // bilinear for upscaling
        float u = (x + 0.5f) * fx - 0.5f, v = (y + 0.5f) * fy - 0.5f;
        int x0 = std::max(0, int(std::floor(u))), y0 = std::max(0, int(std::floor(v)));
        int x1 = std::min(sw - 1, x0 + 1), y1 = std::min(sh - 1, y0 + 1);
        float ax = std::clamp(u - x0, 0.f, 1.f), ay = std::clamp(v - y0, 0.f, 1.f);
        const float *p00 = &pm[(size_t(y0) * sw + x0) * 4];
        const float *p01 = &pm[(size_t(y0) * sw + x1) * 4];
        const float *p10 = &pm[(size_t(y1) * sw + x0) * 4];
        const float *p11 = &pm[(size_t(y1) * sw + x1) * 4];
        for (int c = 0; c < 4; c++)
          acc[c] = (p00[c] * (1 - ax) + p01[c] * ax) * (1 - ay) +
                   (p10[c] * (1 - ax) + p11[c] * ax) * ay;
      }
      for (int c = 0; c < 4; c++)
        row[x * 4 + c] = uint8_t(std::lround(std::clamp(acc[c], 0.f, 255.f)));
    }
  }
}

} // namespace vdrfe
