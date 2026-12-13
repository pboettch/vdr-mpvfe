// SPDX-License-Identifier: GPL-2.0-or-later
//
// Timestamp rewriting for VDR's I-frame trick modes.
//
// In fast forward / fast rewind (and slow rewind) VDR sends only I-frames,
// without audio, and their PTS jump forward or even run backwards. xine's
// vdr input ignored those timestamps and showed every frame for a fixed
// time. The retimer does the same for a timestamp-driven player: it puts
// the video PES timestamps on an even synthetic timeline and remembers
// which original PTS each synthetic time stands for, so the position
// reported to VDR (GETSTC) is still the real one.
#pragma once

#include "h264_renumber.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace vdrfe {

class TsRetimer {
public:
  // Start rewriting PES timestamps of `video_pid` (TS) or of all video
  // PES (PES streams: `video_pid` -1); each new picture group is shown
  // `interval` (90 kHz) after the previous one. For H.264 (`h264`) the
  // pictures are also renumbered (see H264Renumber).
  void start(int video_pid, int64_t interval, bool h264 = false);
  void stop() { active_ = false; }
  bool active() const { return active_; }

  // Forget the timeline (stream flushed). Keeps active/pid/interval.
  void reset_timeline();

  // Rewrite timestamps in place. `data` is a sequence of 188 byte TS
  // packets (a partial trailing packet is left alone).
  void process(uint8_t *data, size_t len);

  // Same for a PES stream (old VDR recordings): a sequence of PES packets,
  // which may continue in the next call.
  void process_pes(uint8_t *data, size_t len);

  // Original PTS of the picture shown at synthetic time `t`; the first
  // picture's for t < 0 (unknown) or before it; -1 without a timeline.
  int64_t original_for(int64_t t) const;
  bool has_timeline() const { return !map_.empty(); }
  size_t pictures() const { return pictures_; }  // groups started so far
  int64_t interval() const { return interval_; }
  // synthetic time of the oldest picture still remembered (-1: none)
  int64_t first_picture() const { return map_.empty() ? -1 : map_.front().first; }
  const H264Renumber &renumber() const { return renumber_; }
  std::pair<int64_t, int64_t> last_picture() const
  {
    return map_.empty() ? std::make_pair(INT64_C(-1), INT64_C(-1)) : map_.back();
  }

  static int64_t read_ts(const uint8_t *p);
  static void    write_ts(uint8_t *p, int prefix, int64_t ts);

private:
  void rewrite_pes(uint8_t *pes, size_t n);

  bool    active_   = false;
  int     pid_      = -1;
  int64_t interval_ = 0;
  bool    h264_     = false;
  H264Renumber renumber_;
  std::vector<H264Renumber::Segment> segs_;
  size_t  pes_skip_ = 0;  // rest of a PES packet continuing in the next call

  bool    have_group_ = false;
  int64_t orig_base_  = 0;   // original PTS of the current group
  int64_t orig_last_  = 0;   // last original PTS seen
  int64_t fake_base_  = 0;   // synthetic PTS of the current group
  std::deque<std::pair<int64_t, int64_t>> map_;  // synthetic -> original
  size_t pictures_ = 0;
};

} // namespace vdrfe
