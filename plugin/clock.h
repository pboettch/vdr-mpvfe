// SPDX-License-Identifier: GPL-2.0-or-later
//
// The server's view of the stream position, without VDR headers (unit
// tested with the client's tests).
//
// The device hands frames out to the clients. A client that negotiated
// CLOCK reports the picture it shows ("CLOCK <gen> <pts> <speed> <age>");
// GetSTC() then answers from the last report, extrapolated by the time
// since, instead of asking over the network (docs/server-plugin.md).
// PACE uses the same position to keep VDR from reading further ahead than
// a few seconds of playing time.
//
// Generations: every flush (DISCARD) starts one, named by the stream
// position the DISCARD carries, which the client knows too. Reports of an
// older generation are dropped.
#pragma once

#include <cstdint>
#include <deque>

namespace mpvfe {

constexpr int64_t kPtsMask = (int64_t(1) << 33) - 1;

// a - b for 33 bit PTS values, in (-2^32, 2^32].
int64_t pts_diff(int64_t a, int64_t b);

class StreamClock {
public:
  // Until the first picture of a generation is shown the position is this
  // far before the first frame handed out (or the last position, while
  // nothing was handed out yet). VDR 2.8 compares the position with the
  // last cut mark right after Play; a mark can be any frame up to a GOP
  // before the I-frame shown there (docs/lessons.md).
  static constexpr int64_t kBeforeFirst = 2 * 90000;

  // A flush: what was handed out is dropped. `gen` is the DISCARD position.
  void flush(uint64_t gen, int64_t now_us);
  // Trick play with I-frames only (fast forward/rewind, slow rewind): the
  // position is the picture shown, not extrapolated; pacing counts pictures.
  void set_iframes(bool on) { iframes_ = on; }
  bool iframes() const { return iframes_; }

  // The primary client changed: its predecessor's reports, and the data
  // handed out before, do not count. The new client may have got none of
  // that data (it joined a paused replay); counted, PACE held VDR back
  // until it reported a picture, which it never could. Until it reports,
  // the position stays the last one known.
  void new_client(int64_t now_us);

  // A video frame with this PTS was handed out in the current generation.
  void frame_sent(int64_t pts);

  // The PTS can jump within a generation, without a flush: VDR skips the
  // parts between cutting marks ("Skip edited parts"), and recordings have
  // reception gaps. A step of more than this between two frames in a row
  // starts a new stretch; the time between two stretches is not playing
  // time. Frames in coding order are less than this apart.
  static constexpr int64_t kJump = 90000;  // 1 s

  // In I-frame trick play one picture can come in several video PES: an
  // interlaced picture coded as two fields (PAFF, common in HD broadcasts)
  // has one PES per field, 20 ms apart. A PES within this of the previous
  // one continues its picture (the client's TsRetimer groups the same way).
  static constexpr int64_t kSamePicture = 4500;  // 50 ms
  // True if a video PES with this PTS continues the last picture handed out.
  bool continues_picture(int64_t pts) const;

  // A report from the primary client. `speed_milli`: playing speed in
  // 1/1000 (1000 = normal, 0 = paused or trick play), `age_us`: how old
  // the report was when sent. Returns false if it belongs to an older
  // generation (or a newer one the server does not know: never trusted).
  bool report(uint64_t gen, int64_t pts, int speed_milli, int64_t age_us, int64_t now_us);

  // Position for GetSTC (33 bit), or -1 if nothing is known yet.
  int64_t stc(int64_t now_us) const;

  // PACE: how far the handed out data reaches beyond the picture on
  // screen. In normal play in 90 kHz ticks of playing time (PTS jumps do
  // not count), in I-frame trick play in pictures. Zero while nothing was
  // handed out.
  int64_t ahead_ticks(int64_t now_us) const;
  int     ahead_pictures() const;

  uint64_t gen() const { return gen_; }
  bool shown() const { return have_report_; }
  bool sent_any() const { return !sent_.empty(); }
  // Highest PTS handed out since the last jump (B-frames come after their
  // reference), -1: none.
  int64_t max_sent() const { return stretches_.empty() ? -1 : stretches_.back().last; }

private:
  uint64_t gen_ = 0;
  bool iframes_ = false;

  // Video frames handed out in this generation, in order (bounded).
  std::deque<int64_t> sent_;  // in I-frame trick play one per picture
  int64_t last_sent_ = -1;    // PTS of the last video PES handed out
  // Frames handed out without a PTS jump between them: lowest and highest
  // PTS. The front one holds the picture on screen, as far as reported.
  struct Stretch {
    int64_t first, last;
    bool has(int64_t pts) const;
  };
  static constexpr size_t kMaxStretches = 64;  // a broken stream: drop the oldest
  std::deque<Stretch> stretches_;

  bool    have_report_ = false;
  int64_t rep_pts_ = 0;
  int     rep_speed_ = 0;
  int64_t rep_time_us_ = 0;  // when the reported picture was shown, server clock

  int64_t last_pos_ = -1;    // last known position, carried over flushes
  bool    keep_last_ = false;  // new client: last_pos_ until it reports
};

// A clock client that reads its data but whose picture does not move holds
// PACE, and with it VDR and every other client, for good: a client that
// never shows the first picture of a replay sends no report at all (its
// audio output did not start after the HDMI cable was pulled; real VDR,
// docs/lessons.md). PaceWatch tells when PACE has held VDR back without a
// break for kStuckUs; the server then takes the clock from another client.
class PaceWatch {
public:
  static constexpr int64_t kStuckUs = 5 * 1000000;
  // VDR asks while it waits for data room every few ms; a longer gap (VDR
  // paused, the replay ended) starts a new hold.
  static constexpr int64_t kGapUs = 500000;

  // PACE was asked: `allows` is its answer. True once it has said no
  // without a break for kStuckUs (then it starts counting anew).
  bool held(bool allows, int64_t now_us);
  void reset() { since_us_ = -1; }

private:
  int64_t since_us_ = -1;  // start of the hold, -1: not holding
  int64_t last_us_ = -1;   // last time asked while holding
};

// Whether a client's picture moves: two reports of one generation with
// different positions. A new generation (a flush) does not count: its
// first picture comes without any playing.
class ReportMotion {
public:
  // A CLOCK report; true if the picture moved since the previous one.
  bool report(uint64_t gen, int64_t pts);

private:
  bool     have_ = false;
  uint64_t gen_ = 0;
  int64_t  pts_ = 0;
};

} // namespace mpvfe
