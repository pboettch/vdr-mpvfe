// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantize.h"

#include <unordered_map>

namespace vdrfe {

namespace {

uint32_t key_of(uint32_t c, int bits)
{
  if ((c >> 24) == 0)
    return 0;  // fully transparent, whatever the color
  uint32_t m = (0xffu << (8 - bits)) & 0xffu;
  uint32_t mask = (m << 24) | (m << 16) | (m << 8) | m;
  return (c & mask) | 0x01000000u;  // never 0: transparent stays apart
}

} // namespace

std::vector<uint32_t> quantize_argb(const uint32_t *px, size_t n, std::vector<uint8_t> &index)
{
  index.assign(n, 0);
  for (int bits = 8; bits >= 1; bits--) {
    std::unordered_map<uint32_t, uint32_t> slot;
    std::vector<uint32_t> keys(n);
    bool fits = true;
    for (size_t i = 0; i < n && fits; i++) {
      keys[i] = key_of(px[i], bits);
      auto it = slot.find(keys[i]);
      if (it == slot.end()) {
        if (slot.size() == 256)
          fits = false;
        else
          slot.emplace(keys[i], uint32_t(slot.size()));
      }
    }
    if (!fits)
      continue;
    std::vector<uint64_t> sum(slot.size() * 4, 0), count(slot.size(), 0);
    for (size_t i = 0; i < n; i++) {
      uint32_t s = slot[keys[i]];
      index[i] = uint8_t(s);
      for (int ch = 0; ch < 4; ch++)
        sum[s * 4 + ch] += (px[i] >> (8 * ch)) & 0xff;
      count[s]++;
    }
    std::vector<uint32_t> palette(slot.size());
    for (size_t s = 0; s < slot.size(); s++) {
      uint32_t c = 0;
      for (int ch = 0; ch < 4; ch++)
        c |= uint32_t((sum[s * 4 + ch] + count[s] / 2) / count[s]) << (8 * ch);
      palette[s] = c;
    }
    return palette;
  }
  return {0};  // not reached: one bit per channel gives at most 17 colors
}

} // namespace vdrfe
