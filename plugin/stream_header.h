// SPDX-License-Identifier: GPL-2.0-or-later
//
// The current PAT and PMT packets, for clients that connect mid-stream
// (no VDR headers: unit tested with the client's tests).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mpvfe {

class StreamHeader {
public:
  static constexpr size_t kPacket = 188;
  // PAT and PMT need a few; a stream that only ever continues a PMT must
  // not grow this.
  static constexpr size_t kMaxPackets = 64;

  // A PAT packet starts a new header.
  void pat(const uint8_t *ts)
  {
    data_.assign(ts, ts + kPacket);
  }

  // A PMT packet. One that starts a section replaces the PMT of its PID: the
  // PMT can repeat more often than the PAT.
  void pmt(const uint8_t *ts)
  {
    if (ts[1] & 0x40) {
      std::vector<uint8_t> keep;
      for (size_t i = 0; i < data_.size(); i += kPacket)
        if (pid(&data_[i]) != pid(ts))
          keep.insert(keep.end(), data_.begin() + i, data_.begin() + i + kPacket);
      data_ = std::move(keep);
    }
    if (data_.size() < kMaxPackets * kPacket)
      data_.insert(data_.end(), ts, ts + kPacket);
  }

  void clear() { data_.clear(); }
  const std::vector<uint8_t> &data() const { return data_; }

private:
  static int pid(const uint8_t *ts) { return (ts[1] & 0x1f) << 8 | ts[2]; }

  std::vector<uint8_t> data_;
};

} // namespace mpvfe
