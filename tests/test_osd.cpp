// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "osd_compositor.h"

using namespace vdrfe;

namespace {

OsdCommand make_argb_window(int wnd, int x, int y, int w, int h, Argb color, uint8_t layer = 0)
{
  std::vector<Argb> px(size_t(w) * h, color);
  OsdCommand c;
  c.hdr.cmd   = OsdCmdId::SetArgbRle;
  c.hdr.wnd   = uint8_t(wnd);
  c.hdr.layer = layer;
  c.hdr.x = uint16_t(x);
  c.hdr.y = uint16_t(y);
  c.hdr.w = uint16_t(w);
  c.hdr.h = uint16_t(h);
  c.data  = encode_argb_rle(px.data(), w, h, c.hdr.num_rle);
  c.hdr.datalen  = uint32_t(c.data.size());
  c.hdr.has_data = true;
  return c;
}

OsdCommand simple(OsdCmdId id, int wnd = 0, int w = 0, int h = 0, uint8_t flags = 0)
{
  OsdCommand c;
  c.hdr.cmd   = id;
  c.hdr.wnd   = uint8_t(wnd);
  c.hdr.w     = uint16_t(w);
  c.hdr.h     = uint16_t(h);
  c.hdr.flags = flags;
  return c;
}

} // namespace

TEST(osd_header_roundtrip)
{
  OsdCommandHeader h;
  h.cmd = OsdCmdId::SetHdmv;
  h.wnd = 3;
  h.layer = 2;
  h.pts = 0x123456789LL;
  h.delay_ms = 40;
  h.x = 102; h.y = 542; h.w = 1112; h.h = 121;
  h.datalen = 956; h.num_rle = 77; h.has_data = true;
  h.colors = 3; h.has_palette = true;
  h.dirty = {1, 2, 3, 4};
  h.flags = 0x12; h.scaling = 2;
  uint8_t buf[62];
  CHECK_EQ(write_osd_header(h, buf), size_t(62));
  OsdCommandHeader r;
  CHECK(parse_osd_header(buf, sizeof(buf), r));
  CHECK_EQ(int(r.cmd), int(OsdCmdId::SetHdmv));
  CHECK_EQ(r.pts, h.pts);
  CHECK_EQ(r.x, 102); CHECK_EQ(r.h, 121);
  CHECK_EQ(r.datalen, 956u);
  CHECK_EQ(r.payload_size(), size_t(3 * 4 + 956));
  CHECK_EQ(int(r.flags), 0x12);
  CHECK_EQ(int(r.scaling), 2);
  CHECK_EQ(r.dirty.y2, 4);
}

TEST(osd_header_rejects_short_and_huge)
{
  uint8_t buf[62] = {0};
  buf[0] = 59;
  OsdCommandHeader r;
  CHECK(!parse_osd_header(buf, sizeof(buf), r));
  OsdCommandHeader h;
  h.colors = 100000;
  h.has_palette = true;
  write_osd_header(h, buf);
  CHECK(!parse_osd_header(buf, sizeof(buf), r));
}

TEST(osd_header_rejects_impossible_sizes)
{
  // A bitmap is allocated from its size alone: 65535x65535 with a few bytes
  // of data are 17 GB.
  auto accepts = [](OsdCmdId cmd, int w, int h) {
    OsdCommandHeader o, r;
    o.cmd = cmd;
    o.w = uint16_t(w);
    o.h = uint16_t(h);
    uint8_t buf[62];
    write_osd_header(o, buf);
    return parse_osd_header(buf, sizeof(buf), r);
  };
  for (OsdCmdId cmd : {OsdCmdId::Size, OsdCmdId::SetRle, OsdCmdId::SetArgbRle}) {
    CHECK(accepts(cmd, 1920, 1080));
    CHECK(accepts(cmd, 3840, 2160));
    CHECK(accepts(cmd, 4096, 4096));
    CHECK(!accepts(cmd, 65535, 65535));
    CHECK(!accepts(cmd, 4096, 4097));
    CHECK(!accepts(cmd, 65535, 300));
  }
  CHECK(accepts(OsdCmdId::Close, 0, 0));
}

TEST(compositor_size_set_close)
{
  OsdCompositor c;
  CHECK(c.apply(simple(OsdCmdId::Size, 0, 1280, 720)));
  CHECK_EQ(c.width(), 1280);
  CHECK(!c.apply(simple(OsdCmdId::Size, 0, 1280, 720)));  // unchanged
  CHECK(c.apply(make_argb_window(1, 100, 50, 20, 10, 0xff00ff00)));
  int x, y, w, h;
  CHECK(c.bounds(x, y, w, h));
  CHECK_EQ(x, 100); CHECK_EQ(y, 50); CHECK_EQ(w, 20); CHECK_EQ(h, 10);
  auto img = c.compose();
  CHECK_EQ(img.at(105, 55), 0xff00ff00u);
  CHECK_EQ(img.at(99, 55), 0u);
  // close with REFRESH flag is ignored (xineliboutput semantics)
  CHECK(!c.apply(simple(OsdCmdId::Close, 1, 0, 0, OSDFLAG_REFRESH)));
  CHECK(!c.empty());
  CHECK(c.apply(simple(OsdCmdId::Close, 1)));
  CHECK(c.empty());
  CHECK(!c.bounds(x, y, w, h));
}

TEST(compositor_layers_and_alpha)
{
  OsdCompositor c;
  c.apply(simple(OsdCmdId::Size, 0, 100, 100));
  // window 5 on layer 0, window 2 on layer 1 -> window 2 is on top
  c.apply(make_argb_window(5, 0, 0, 10, 10, 0xffff0000, 0));
  c.apply(make_argb_window(2, 5, 5, 10, 10, 0xff0000ff, 1));
  auto img = c.compose();
  CHECK_EQ(img.at(7, 7), 0xff0000ffu);
  CHECK_EQ(img.at(2, 2), 0xffff0000u);
  // semi transparent white over opaque red
  c.apply(make_argb_window(9, 0, 0, 1, 1, 0x80ffffff, 7));
  img = c.compose();
  Argb p = img.at(0, 0);
  CHECK_EQ(p >> 24, 0xffu);
  CHECK(((p >> 16) & 0xff) == 0xff);
  CHECK(((p >> 8) & 0xff) > 0x70 && ((p >> 8) & 0xff) < 0x90);
}

TEST(compositor_clips_to_canvas)
{
  OsdCompositor c;
  c.apply(simple(OsdCmdId::Size, 0, 50, 50));
  c.apply(make_argb_window(0, 40, 40, 20, 20, 0xffffffff));
  int x, y, w, h;
  CHECK(c.bounds(x, y, w, h));
  CHECK_EQ(w, 10);
  CHECK_EQ(h, 10);
  auto img = c.compose();
  CHECK_EQ(img.at(49, 49), 0xffffffffu);
}

TEST(compositor_refresh_without_data_moves_palette_window)
{
  OsdCompositor c;
  OsdCommand w = make_argb_window(1, 0, 0, 4, 4, 0xff112233);
  // same bitmap as a LUT8 window (palette types replace the window)
  w.hdr.cmd = OsdCmdId::SetLut8;
  w.palette = {0x22, 0x33, 0x11, 0xff};  // g b r a
  w.hdr.colors = 1;
  w.data.assign(16, 0);
  w.hdr.datalen = 16;
  CHECK(c.apply(w));
  OsdCommand mv = simple(OsdCmdId::SetLut8, 1, 4, 4);
  mv.hdr.x = 10;
  CHECK(c.apply(mv));
  CHECK_EQ(c.windows().at(1).x, 10);
  CHECK_EQ(c.windows().at(1).img.at(0, 0), 0xff112233u);
}

TEST(compositor_argb_updates_are_partial)
{
  // VDR menus redraw only the changed lines: earlier content must stay
  OsdCompositor c;
  c.apply(simple(OsdCmdId::Size, 0, 200, 100));
  CHECK(c.apply(make_argb_window(0, 10, 10, 100, 50, 0xff0000ff)));   // menu
  CHECK(c.apply(make_argb_window(0, 10, 30, 100, 10, 0xffffff00)));   // one line
  auto img = c.compose();
  CHECK_EQ(img.at(20, 15), 0xff0000ffu);  // untouched part
  CHECK_EQ(img.at(20, 35), 0xffffff00u);  // updated line
  CHECK_EQ(img.at(150, 80), 0u);
  int x, y, w, h;
  CHECK(c.bounds(x, y, w, h));
  CHECK_EQ(x, 10); CHECK_EQ(y, 10); CHECK_EQ(w, 100); CHECK_EQ(h, 50);
  // an update replaces pixels (a transparent rect punches a hole)
  c.apply(make_argb_window(0, 10, 10, 5, 5, 0x00000000));
  CHECK_EQ(c.compose().at(12, 12), 0u);
  // refresh-close keeps it, real close drops the canvas
  CHECK(!c.apply(simple(OsdCmdId::Close, 0, 0, 0, OSDFLAG_REFRESH)));
  CHECK(c.apply(simple(OsdCmdId::Close, 0)));
  CHECK(c.apply(make_argb_window(0, 50, 50, 5, 5, 0xff00ff00)));
  CHECK_EQ(c.compose().at(20, 15), 0u);
  // OSD_Size starts a fresh canvas with the next update
  c.apply(simple(OsdCmdId::Size, 0, 200, 100));
  CHECK_EQ(c.compose().at(52, 52), 0xff00ff00u);  // still shown until then
  c.apply(make_argb_window(0, 0, 0, 1, 1, 0xffffffff));
  CHECK_EQ(c.compose().at(52, 52), 0u);
}

TEST(compositor_bad_bitmap_reports_error)
{
  OsdCompositor c;
  OsdCommand bad = make_argb_window(1, 0, 0, 4, 4, 0xff112233);
  bad.data.resize(2);
  std::string err;
  CHECK(!c.apply(bad, &err));
  CHECK(!err.empty());
  CHECK(c.empty());
}

TEST(scale_premultiplies)
{
  ArgbImage src(2, 1);
  src.at(0, 0) = 0x80ff0000;  // half transparent red
  src.at(1, 0) = 0xff0000ff;  // opaque blue
  uint8_t out[8];
  scale_to_premultiplied_bgra(src, 0, 0, 2, 1, 2, 1, out, 8);
  // BGRA premultiplied
  CHECK_EQ(int(out[0]), 0);
  CHECK_EQ(int(out[2]), 128);
  CHECK_EQ(int(out[3]), 128);
  CHECK_EQ(int(out[4]), 255);
  CHECK_EQ(int(out[7]), 255);
}

TEST(scale_up_and_down)
{
  ArgbImage src(4, 4, 0xffffffff);
  std::vector<uint8_t> up(8 * 8 * 4), down(2 * 2 * 4);
  scale_to_premultiplied_bgra(src, 0, 0, 4, 4, 8, 8, up.data(), 8 * 4);
  scale_to_premultiplied_bgra(src, 0, 0, 4, 4, 2, 2, down.data(), 2 * 4);
  for (auto b : up)
    CHECK_EQ(int(b), 255);
  for (auto b : down)
    CHECK_EQ(int(b), 255);
}
