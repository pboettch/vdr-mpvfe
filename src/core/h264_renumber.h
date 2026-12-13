// SPDX-License-Identifier: GPL-2.0-or-later
//
// H.264 picture renumbering for I-frame trick play.
//
// In fast rewind VDR sends I-frames in reverse order. Their frame_num and
// picture order count run backwards, and libavcodec (like any conforming
// decoder) drops every picture that is "older" than the last one it
// output. The renumberer rewrites frame_num and pic_order_cnt_lsb in the
// slice headers so that the pictures count upwards in arrival order. Both
// fields are fixed-width, so the rewrite happens in place; a slice whose
// rewrite would need a different emulation prevention layout is left
// untouched.
#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace vdrfe {

class H264Renumber {
public:
  using Segment = std::pair<uint8_t *, size_t>;

  // Start counting from scratch (new trick play sequence). Parameter sets
  // seen so far are kept.
  void reset();

  // Process a run of elementary stream bytes, given as segments that are
  // consecutive in the stream (the payloads of successive TS packets).
  // NAL units must start inside the run; headers cut off at its end are
  // left alone.
  void process(const std::vector<Segment> &segs);

  size_t rewritten() const { return rewritten_; }
  size_t skipped() const { return skipped_; }

private:
  struct Sps {
    bool valid = false;
    bool separate_colour_plane = false;
    bool frame_mbs_only = true;
    int  log2_max_frame_num = 4;
    int  poc_type = 0;
    int  log2_max_poc_lsb = 4;
  };
  struct Pps {
    bool valid = false;
    int  sps_id = 0;
  };

  void handle_nal(const std::vector<uint8_t *> &esc);
  bool parse_sps(const std::vector<uint8_t> &rbsp);
  bool parse_pps(const std::vector<uint8_t> &rbsp);
  void rewrite_slice(int nal_type, const std::vector<uint8_t *> &esc);

  Sps sps_[32];
  Pps pps_[256];

  int64_t pic_      = -1;  // pictures started
  int     cur_fn_   = -1;  // original frame_num of the current picture
  int     first_lsb_ = 0;  // original POC lsb of its first slice
  bool    first_bottom_ = false;
  size_t  rewritten_ = 0, skipped_ = 0;
};

} // namespace vdrfe
