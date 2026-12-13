// SPDX-License-Identifier: GPL-2.0-or-later
//
// Silent AC-3 / E-AC-3 audio for I-frame trick play with passthrough.
//
// VDR sends no audio in fast forward / fast rewind. mpv closes its audio
// output while no audio track is selected, and reopening a passthrough
// stream right afterwards stalls on PipeWire (see docs/lessons.md). xine
// never closed its output. So with passthrough the session fills the
// trick play stream with silent frames of the track's codec, on the same
// synthetic timeline as the retimed pictures: mpv keeps the track and its
// passthrough output open, with an unchanged format.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vdrfe {

class SilentAudio {
public:
  // 48 kHz stereo frame of 1536 samples
  static constexpr int64_t kFrameTicks = 2880;  // 32 ms in 90 kHz

  // Start a new track: `pid` carries AC-3 (`eac3` false) or E-AC-3.
  void start(int pid, bool eac3);
  void stop() { pid_ = -1; }
  bool active() const { return pid_ >= 0; }
  int  pid() const { return pid_; }

  // New timeline (stream flushed): the next frames start at the next
  // fill() call's `from`.
  void reset() { next_ = -1; }

  // Append TS packets with silent frames covering [from or where the last
  // call stopped, until). Timestamps are 33 bit PTS values.
  void fill(int64_t from, int64_t until, std::vector<uint8_t> &out);

  int64_t next() const { return next_; }

  // One frame as PES packetized into 188 byte TS packets.
  static void packetize(int pid, bool eac3, int64_t pts, uint8_t &cc, std::vector<uint8_t> &out);

private:
  int     pid_  = -1;
  bool    eac3_ = false;
  int64_t next_ = -1;  // PTS of the next frame
  uint8_t cc_   = 0;   // continuity counter
};

} // namespace vdrfe
