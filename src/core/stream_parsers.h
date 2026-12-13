// SPDX-License-Identifier: GPL-2.0-or-later
//
// Incremental parsers for the two TCP channels of the xineliboutput
// network protocol. Both are pure (no I/O) so they can be unit tested and
// fuzzed.
#pragma once

#include "osd_command.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace vdrfe {

// Control channel: CRLF terminated text lines. The line "OSDCMD" is followed
// by a binary OSD command (header, palette, data).
class ControlStreamParser {
public:
  std::function<void(const std::string &line)> on_line;
  std::function<void(OsdCommand &&cmd)>         on_osd;

  // Feed received bytes. Returns false on a protocol error; the parser
  // is then unusable until reset().
  bool feed(const uint8_t *data, size_t len);
  void reset();
  const std::string &error() const { return error_; }

  static constexpr size_t kMaxLine = 64 * 1024;

private:
  void finish_osd();
  enum class State { Line, OsdSize, OsdHeader, OsdPayload, Failed };
  State   state_ = State::Line;
  std::string line_;
  std::vector<uint8_t> buf_;
  size_t  need_ = 0;
  OsdCommand cur_;
  std::string error_;
};

// Data channel: [u64 pos][u32 len][u8 stream id] + len bytes payload.
struct DataFrame {
  uint64_t pos    = 0;
  uint8_t  stream = 0;
  std::vector<uint8_t> payload;
};

enum StreamId : uint8_t {
  kSidVdr      = 0x00,  // primary audio/video (MPEG-TS or PES)
  kSidPipFirst = 0x01,
  kSidPipLast  = 0x11,
  kSidPadding  = 0xfd,
  kSidOsd      = 0xfe,
  kSidControl  = 0xff,  // in-band control message ("CMD\r\n\0")
};

constexpr size_t kDataHeaderSize = 13;

class DataStreamParser {
public:
  std::function<void(DataFrame &&frame)> on_frame;

  bool feed(const uint8_t *data, size_t len);
  void reset();
  const std::string &error() const { return error_; }

  static constexpr uint32_t kMaxFrame = 16u * 1024 * 1024;

private:
  uint8_t  hdr_[kDataHeaderSize];
  size_t   hdr_fill_ = 0;
  bool     in_payload_ = false;
  DataFrame cur_;
  size_t   need_ = 0;
  bool     failed_ = false;
  std::string error_;
};

// Serialize a data frame header (for tests / mock server).
void write_data_header(uint8_t *out13, uint64_t pos, uint32_t len, uint8_t stream);

} // namespace vdrfe
