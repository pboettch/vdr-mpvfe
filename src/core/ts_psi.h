// SPDX-License-Identifier: GPL-2.0-or-later
//
// Remembers the most recent PAT and PMT of an MPEG-TS stream so they can
// be re-inserted at the start of a new demuxer session (after a flush the
// server does not necessarily repeat them before the next video frame).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vdrfe {

constexpr size_t kTsPacketSize = 188;

enum class PayloadKind { Unknown, TransportStream, Pes };

// Classify the start of a payload (0x47 sync byte or 00 00 01 start code).
PayloadKind classify_payload(const uint8_t *p, size_t n);

// PTS (33 bit) of the first PES packet with a PTS that starts in `p`: TS
// packets (`ts`) or a PES stream (MPEG-2 PES headers). Any stream, like
// VDR's TsGetPts(). -1 if there is none.
int64_t first_pts(const uint8_t *p, size_t n, bool ts);

class TsPsiCache {
public:
  // Inspect TS packets (n should be a multiple of 188; a trailing partial
  // packet is ignored).
  void feed(const uint8_t *p, size_t n);

  // PAT followed by PMT packets, or empty if not both are known yet.
  std::vector<uint8_t> psi() const;

  int  pmt_pid() const { return pmt_pid_; }
  void clear();

  struct EsInfo {
    int pid = -1;
    int stream_type = 0;
    bool is_audio() const;
    bool is_video() const;
  };
  // Elementary streams listed in the last complete PMT.
  const std::vector<EsInfo> &streams() const { return streams_; }

  // Audio PID that carried data most recently (-1 if none). VDR forwards
  // only the selected audio track although the PMT lists all of them.
  int active_audio_pid() const { return active_audio_pid_; }
  // A new stream starts: its audio track is known again from its first
  // audio packet (PAT/PMT stay, a seek repeats them).
  void forget_active_audio() { active_audio_pid_ = -1; }

private:
  void on_packet(const uint8_t *pkt);
  void parse_pmt(const std::vector<uint8_t> &pkts);

  // A section has up to 1 KB, 6 packets; more with adaptation fields.
  static constexpr size_t kMaxPmtPackets = 32;

  std::vector<uint8_t> pat_;
  std::vector<uint8_t> pmt_;      // complete PMT section packets
  std::vector<uint8_t> pmt_acc_;  // PMT being collected
  int pmt_pid_ = -1;
  std::vector<EsInfo> streams_;
  int active_audio_pid_ = -1;
};

} // namespace vdrfe
