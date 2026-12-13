// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "rle.h"

#include <random>

using namespace vdrfe;

namespace {

// A LUT8 test pattern with long runs, single pixels and transparency.
std::vector<uint8_t> make_lut8(int w, int h, unsigned seed)
{
  std::mt19937 rng(seed);
  std::vector<uint8_t> img(size_t(w) * h);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      uint8_t v;
      if (y % 7 == 0)
        v = 0;                      // transparent line
      else if (x < w / 3)
        v = uint8_t(1 + (y % 3));   // long runs
      else if (x < w / 2)
        v = uint8_t(rng() % 4);     // noise, includes 0
      else
        v = uint8_t((x / 70) % 16); // medium runs (> 64 -> 2 byte lengths)
      img[size_t(y) * w + x] = v;
    }
  return img;
}

std::vector<Argb> test_palette()
{
  std::vector<Argb> pal(256, 0);
  for (int i = 1; i < 256; i++)
    pal[i] = 0xff000000u | (uint32_t(i * 37 % 256) << 16) | (uint32_t(i * 91 % 256) << 8) |
             uint32_t(i * 13 % 256);
  pal[3] = 0x80123456;  // semi transparent
  return pal;
}

} // namespace

TEST(palette_rgb_byte_order)
{
  // g, b, r, a  (verified against a live VDR: yellow fcc024)
  const uint8_t raw[] = {0xc0, 0x24, 0xfc, 0xff};
  auto pal = palette_to_argb(raw, 1, false);
  CHECK_EQ(pal[0], 0xfffcc024u);
  CHECK_EQ(pal[1], 0u);
  CHECK_EQ(pal.size(), size_t(256));
}

TEST(palette_yuv_conversion)
{
  // black, white and mid grey in BT.601 limited range
  const uint8_t raw[] = {128, 128, 16, 255, 128, 128, 235, 255, 128, 128, 126, 0x40};
  auto pal = palette_to_argb(raw, 3, true);
  CHECK_EQ(pal[0], 0xff000000u);
  CHECK_EQ(pal[1], 0xffffffffu);
  CHECK_EQ(pal[2] >> 24, 0x40u);
  CHECK((pal[2] & 0xff) > 120 && (pal[2] & 0xff) < 135);
}

TEST(hdmv_roundtrip)
{
  for (int w : {1, 2, 63, 64, 65, 300, 1112}) {
    int h = 37;
    auto img = make_lut8(w, h, unsigned(w));
    uint32_t n = 0;
    auto rle = encode_hdmv(img.data(), w, h, n);
    auto pal = test_palette();
    ArgbImage out;
    CHECK(decode_hdmv(rle.data(), rle.size(), pal, w, h, out));
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
        CHECK_EQ(out.at(x, y), pal[img[size_t(y) * w + x]]);
  }
}

TEST(hdmv_rejects_truncated_and_overlong)
{
  int w = 100, h = 10;
  auto img = make_lut8(w, h, 1);
  uint32_t n = 0;
  auto rle = encode_hdmv(img.data(), w, h, n);
  auto pal = test_palette();
  ArgbImage out;
  CHECK(!decode_hdmv(rle.data(), rle.size() / 2, pal, w, h, out));
  // a run that is longer than the line
  const uint8_t bad[] = {0x00, 0x80 | 0x40 | 0x01, 0x00, 0x05};  // 256 pixels of color 5
  CHECK(!decode_hdmv(bad, sizeof(bad), pal, 100, 1, out));
}

TEST(net_rle_roundtrip)
{
  for (int w : {1, 127, 128, 720}) {
    int h = 23;
    auto img = make_lut8(w, h, 7);
    uint32_t n = 0;
    auto rle = encode_net_rle(img.data(), w, h, n);
    auto pal = test_palette();
    ArgbImage out;
    CHECK(decode_net_rle(rle.data(), rle.size(), n, pal, w, h, out));
    for (size_t i = 0; i < img.size(); i++)
      CHECK_EQ(out.px[i], pal[img[i]]);
  }
}

TEST(net_rle_long_runs_use_two_bytes)
{
  std::vector<uint8_t> img(1000, 9);
  uint32_t n = 0;
  auto rle = encode_net_rle(img.data(), 1000, 1, n);
  CHECK_EQ(n, 1u);
  CHECK_EQ(rle.size(), size_t(3));
  CHECK_EQ(int(rle[0]), 0x80 | (1000 >> 8));
}

TEST(argb_rle_roundtrip)
{
  for (int w : {1, 2, 64, 65, 333, 1920}) {
    int h = 19;
    std::mt19937 rng{unsigned(w)};
    std::vector<Argb> img(size_t(w) * h);
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) {
        Argb v;
        if (y == 3)
          v = 0;  // fully transparent line
        else if (x < w / 4)
          v = 0xff102030;
        else if (x < w / 2)
          v = (rng() % 3 == 0) ? 0 : (0x80000000u | (rng() & 0xffffff));
        else
          v = 0xcc000000u | uint32_t((x / 100) * 0x010203);
        img[size_t(y) * w + x] = v;
      }
    uint32_t n = 0;
    auto rle = encode_argb_rle(img.data(), w, h, n);
    ArgbImage out;
    CHECK(decode_argb_rle(rle.data(), rle.size(), n, w, h, out));
    for (size_t i = 0; i < img.size(); i++) {
      // transparent pixels decode as 0 regardless of their color channels
      Argb expect = (img[i] >> 24) ? img[i] : 0;
      CHECK_EQ(out.px[i], expect);
    }
  }
}

TEST(argb_rle_rejects_garbage)
{
  std::mt19937 rng(42);
  ArgbImage out;
  for (int i = 0; i < 2000; i++) {
    std::vector<uint8_t> junk(rng() % 64);
    for (auto &b : junk)
      b = uint8_t(rng());
    // must not crash; result may be either
    decode_argb_rle(junk.data(), junk.size(), 1000, 16, 4, out);
    decode_hdmv(junk.data(), junk.size(), test_palette(), 16, 4, out);
    decode_net_rle(junk.data(), junk.size(), 1000, test_palette(), 16, 4, out);
  }
  CHECK(true);
}

TEST(lut8_and_raw_argb)
{
  const uint8_t lut[] = {0, 1, 2, 3};
  auto pal = test_palette();
  ArgbImage out;
  CHECK(decode_lut8(lut, 4, pal, 2, 2, out));
  CHECK_EQ(out.at(1, 1), pal[3]);
  CHECK(!decode_lut8(lut, 3, pal, 2, 2, out));
  const uint8_t raw[] = {0x44, 0x33, 0x22, 0x11};
  CHECK(decode_argb_raw(raw, 4, 1, 1, out));
  CHECK_EQ(out.px[0], 0x11223344u);
}
