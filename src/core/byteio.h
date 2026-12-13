// SPDX-License-Identifier: GPL-2.0-or-later
// Big-endian (network order) byte readers.
#pragma once

#include <cstdint>

namespace vdrfe {

inline uint16_t rd_be16(const uint8_t *p)
{
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

inline uint32_t rd_be32(const uint8_t *p)
{
  return (static_cast<uint32_t>(rd_be16(p)) << 16) | rd_be16(p + 2);
}

inline uint64_t rd_be64(const uint8_t *p)
{
  return (static_cast<uint64_t>(rd_be32(p)) << 32) | rd_be32(p + 4);
}

inline void wr_be16(uint8_t *p, uint16_t v)
{
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}

inline void wr_be32(uint8_t *p, uint32_t v)
{
  wr_be16(p, static_cast<uint16_t>(v >> 16));
  wr_be16(p + 2, static_cast<uint16_t>(v));
}

inline void wr_be64(uint8_t *p, uint64_t v)
{
  wr_be32(p, static_cast<uint32_t>(v >> 32));
  wr_be32(p + 4, static_cast<uint32_t>(v));
}

} // namespace vdrfe
