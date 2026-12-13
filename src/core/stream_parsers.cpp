// SPDX-License-Identifier: GPL-2.0-or-later
#include "stream_parsers.h"

#include "byteio.h"

#include <algorithm>
#include <cstring>

namespace vdrfe {

// ------------------------------------------------------------ control

void ControlStreamParser::reset()
{
  state_ = State::Line;
  line_.clear();
  buf_.clear();
  need_ = 0;
  cur_  = OsdCommand();
  error_.clear();
}

void ControlStreamParser::finish_osd()
{
  size_t pb = cur_.hdr.palette_bytes();
  cur_.palette.assign(buf_.begin(), buf_.begin() + pb);
  cur_.data.assign(buf_.begin() + pb, buf_.end());
  buf_.clear();
  state_ = State::Line;
  OsdCommand done = std::move(cur_);
  cur_ = OsdCommand();
  if (on_osd)
    on_osd(std::move(done));
}

bool ControlStreamParser::feed(const uint8_t *data, size_t len)
{
  size_t i = 0;
  while (i < len) {
    switch (state_) {
    case State::Failed:
      return false;

    case State::Line: {
      const uint8_t *nl = static_cast<const uint8_t *>(std::memchr(data + i, '\n', len - i));
      size_t take = nl ? size_t(nl - (data + i)) : len - i;
      line_.append(reinterpret_cast<const char *>(data + i), take);
      i += take;
      if (line_.size() > kMaxLine) {
        error_ = "control line too long";
        state_ = State::Failed;
        return false;
      }
      if (!nl)
        break;
      i++;  // skip '\n'
      if (!line_.empty() && line_.back() == '\r')
        line_.pop_back();
      std::string line;
      line.swap(line_);
      if (line == "OSDCMD") {
        state_ = State::OsdSize;
        cur_   = OsdCommand();
        buf_.clear();
      } else if (on_line) {
        on_line(line);
      }
      break;
    }

    case State::OsdSize: {
      uint8_t sz = data[i++];
      if (sz < kOsdHeaderMinSize) {
        error_ = "invalid OSDCMD header size " + std::to_string(sz);
        state_ = State::Failed;
        return false;
      }
      buf_.assign(1, sz);
      need_  = sz - 1;
      state_ = State::OsdHeader;
      break;
    }

    case State::OsdHeader: {
      size_t take = std::min(need_, len - i);
      buf_.insert(buf_.end(), data + i, data + i + take);
      i += take;
      need_ -= take;
      if (need_)
        break;
      if (!parse_osd_header(buf_.data(), buf_.size(), cur_.hdr)) {
        error_ = "invalid OSDCMD header";
        state_ = State::Failed;
        return false;
      }
      need_ = cur_.hdr.payload_size();
      buf_.clear();
      buf_.reserve(need_);
      state_ = State::OsdPayload;
      if (need_ == 0)
        finish_osd();
      break;
    }

    case State::OsdPayload: {
      size_t take = std::min(need_, len - i);
      buf_.insert(buf_.end(), data + i, data + i + take);
      i += take;
      need_ -= take;
      if (need_ == 0)
        finish_osd();
      break;
    }
    }
  }
  return state_ != State::Failed;
}

// ------------------------------------------------------------ data

void DataStreamParser::reset()
{
  hdr_fill_   = 0;
  in_payload_ = false;
  cur_        = DataFrame();
  need_       = 0;
  failed_     = false;
  error_.clear();
}

bool DataStreamParser::feed(const uint8_t *data, size_t len)
{
  if (failed_)
    return false;
  size_t i = 0;
  while (i < len) {
    if (!in_payload_) {
      size_t take = std::min(kDataHeaderSize - hdr_fill_, len - i);
      std::copy(data + i, data + i + take, hdr_ + hdr_fill_);
      hdr_fill_ += take;
      i += take;
      if (hdr_fill_ < kDataHeaderSize)
        break;
      hdr_fill_ = 0;
      uint32_t flen = rd_be32(hdr_ + 8);
      if (flen > kMaxFrame) {
        failed_ = true;
        error_  = "data frame too large (" + std::to_string(flen) + " bytes)";
        return false;
      }
      cur_ = DataFrame();
      cur_.pos    = rd_be64(hdr_);
      cur_.stream = hdr_[12];
      cur_.payload.reserve(flen);
      need_ = flen;
      in_payload_ = true;
    }
    size_t take = std::min(need_, len - i);
    cur_.payload.insert(cur_.payload.end(), data + i, data + i + take);
    i += take;
    need_ -= take;
    if (need_ == 0) {
      in_payload_ = false;
      if (on_frame)
        on_frame(std::move(cur_));
      cur_ = DataFrame();
    }
  }
  // zero-length frame ending exactly at the buffer end
  if (in_payload_ && need_ == 0) {
    in_payload_ = false;
    if (on_frame)
      on_frame(std::move(cur_));
    cur_ = DataFrame();
  }
  return true;
}

void write_data_header(uint8_t *o, uint64_t pos, uint32_t len, uint8_t stream)
{
  wr_be64(o, pos);
  wr_be32(o + 8, len);
  o[12] = stream;
}

} // namespace vdrfe
