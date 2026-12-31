// SPDX-License-Identifier: GPL-2.0-or-later
//
// ARGB to a palette of at most 256 colors, for OSD clients without ARGB
// overlays (vdr-sxfe or vdr-fbfe on a video driver that has none) when the
// OSD is true color: it was opened while no client or only ARGB clients
// were connected (the mpvfe server plugin).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vdrfe {

// Fills `index` (one byte per pixel) and returns the palette (ARGB, as
// the pixels). Exact if the picture has at most 256 colors; else the
// channels lose low bits until the colors fit, and each palette entry is
// the mean of its pixels. Fully transparent pixels share one entry.
std::vector<uint32_t> quantize_argb(const uint32_t *px, size_t n, std::vector<uint8_t> &index);

} // namespace vdrfe
