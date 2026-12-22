// SPDX-License-Identifier: GPL-2.0-or-later
// ARGB OSD to a palette for clients without ARGB overlays.
#include "minitest.h"
#include "quantize.h"

#include <algorithm>
#include <cstdlib>

using namespace vdrfe;

TEST(quantize_keeps_few_colors_exactly)
{
  std::vector<uint32_t> px = {0xff102030, 0x80ffffff, 0xff102030, 0x00000000, 0x80ffffff};
  std::vector<uint8_t> idx;
  std::vector<uint32_t> pal = quantize_argb(px.data(), px.size(), idx);
  CHECK_EQ(pal.size(), size_t(3));
  for (size_t i = 0; i < px.size(); i++)
    CHECK_EQ(pal[idx[i]], px[i]);
}

TEST(quantize_transparent_pixels_share_one_entry)
{
  std::vector<uint32_t> px = {0x00ff0000, 0x0000ff00, 0x000000ff, 0xff000000};
  std::vector<uint8_t> idx;
  std::vector<uint32_t> pal = quantize_argb(px.data(), px.size(), idx);
  CHECK_EQ(pal.size(), size_t(2));
  CHECK_EQ(idx[0], idx[1]);
  CHECK_EQ(idx[1], idx[2]);
  CHECK_EQ(pal[idx[0]] >> 24, uint32_t(0));
  CHECK_EQ(pal[idx[3]], uint32_t(0xff000000));
}

TEST(quantize_many_colors_fit_in_256_and_stay_close)
{
  // an anti-aliased gradient: 4096 colors
  std::vector<uint32_t> px;
  for (uint32_t r = 0; r < 64; r++)
    for (uint32_t g = 0; g < 64; g++)
      px.push_back(0xff000000 | (r * 4) << 16 | (g * 4) << 8 | 0x40);
  std::vector<uint8_t> idx;
  std::vector<uint32_t> pal = quantize_argb(px.data(), px.size(), idx);
  CHECK(pal.size() <= 256);
  CHECK(pal.size() > 16);
  int worst = 0;
  for (size_t i = 0; i < px.size(); i++)
    for (int ch = 0; ch < 4; ch++) {
      int a = (px[i] >> (8 * ch)) & 0xff, b = (pal[idx[i]] >> (8 * ch)) & 0xff;
      worst = std::max(worst, std::abs(a - b));
    }
  CHECK(worst <= 16);  // 4 bits per channel
}
