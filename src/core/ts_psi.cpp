// SPDX-License-Identifier: GPL-2.0-or-later
#include "ts_psi.h"

namespace vdrfe {

PayloadKind classify_payload(const uint8_t *p, size_t n)
{
  if (n >= 1 && p[0] == 0x47)
    return PayloadKind::TransportStream;
  if (n >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1)
    return PayloadKind::Pes;
  return PayloadKind::Unknown;
}

namespace {

// PES header at `q` (`n` bytes available): its PTS, or -1. Audio, video
// and private stream 1 (AC-3, subtitles) with an MPEG-2 PES header.
int64_t pes_pts(const uint8_t *q, size_t n)
{
  if (n < 14 || q[0] != 0 || q[1] != 0 || q[2] != 1)
    return -1;
  bool es = q[3] == 0xbd || (q[3] >= 0xc0 && q[3] <= 0xef);
  if (!es || (q[6] & 0xc0) != 0x80 || !(q[7] & 0x80))
    return -1;
  return (int64_t(q[9] & 0x0e) << 29) | (int64_t(q[10]) << 22) |
         (int64_t(q[11] & 0xfe) << 14) | (int64_t(q[12]) << 7) | (int64_t(q[13]) >> 1);
}

} // namespace

int64_t first_pts(const uint8_t *p, size_t n, bool ts)
{
  if (ts) {
    for (size_t i = 0; i + kTsPacketSize <= n; i += kTsPacketSize) {
      const uint8_t *k = p + i;
      if (k[0] != 0x47 || !(k[1] & 0x40) || !(k[3] & 0x10))
        continue;  // no sync, no payload unit start, or no payload
      size_t off = 4;
      if (k[3] & 0x20)
        off += 1 + size_t(k[4]);  // adaptation field
      if (off >= kTsPacketSize)
        continue;
      int64_t pts = pes_pts(k + off, kTsPacketSize - off);
      if (pts >= 0)
        return pts;
    }
    return -1;
  }
  size_t off = 0;
  while (off + 6 <= n) {
    const uint8_t *q = p + off;
    if (q[0] != 0 || q[1] != 0 || q[2] != 1)
      return -1;  // not at a header: give up rather than guess
    if (q[3] == 0xba) {  // pack header, MPEG-2 or MPEG-1
      if (off + 14 > n)
        return -1;
      off += (q[4] & 0xc0) == 0x40 ? 14 + (q[13] & 7) : 12;
      continue;
    }
    int64_t pts = pes_pts(q, n - off);
    if (pts >= 0)
      return pts;
    size_t len = (size_t(q[4]) << 8) | q[5];
    if (len == 0)
      return -1;  // unbounded video PES without a PTS
    off += 6 + len;
  }
  return -1;
}

bool TsPsiCache::EsInfo::is_audio() const
{
  switch (stream_type) {
  case 0x03: case 0x04:  // MPEG-1/2 audio
  case 0x0f: case 0x11:  // AAC ADTS / LATM
  case 0x81: case 0x87:  // ATSC AC-3 / E-AC-3
    return true;
  default:
    return false;
  }
}

bool TsPsiCache::EsInfo::is_video() const
{
  switch (stream_type) {
  case 0x01: case 0x02: case 0x10: case 0x1b: case 0x24: case 0x33:
    return true;
  default:
    return false;
  }
}

void TsPsiCache::clear()
{
  pat_.clear();
  pmt_.clear();
  pmt_acc_.clear();
  pmt_pid_ = -1;
  streams_.clear();
  active_audio_pid_ = -1;
}

void TsPsiCache::feed(const uint8_t *p, size_t n)
{
  for (size_t off = 0; off + kTsPacketSize <= n; off += kTsPacketSize)
    if (p[off] == 0x47)
      on_packet(p + off);
}

void TsPsiCache::on_packet(const uint8_t *pkt)
{
  int  pid  = ((pkt[1] & 0x1f) << 8) | pkt[2];
  bool pusi = (pkt[1] & 0x40) != 0;
  if (pid == 0 && pusi) {
    // payload start: pointer field, then section
    int afc = (pkt[3] >> 4) & 3;
    size_t off = 4;
    if (afc == 2 || afc == 0)
      return;
    if (afc == 3)
      off += 1 + pkt[4];
    if (off >= kTsPacketSize)
      return;
    off += 1 + pkt[off];  // pointer field
    if (off + 12 > kTsPacketSize || pkt[off] != 0x00)
      return;
    int section_len = ((pkt[off + 1] & 0x0f) << 8) | pkt[off + 2];
    // first program entry (skip program_number 0 = NIT)
    size_t prog = off + 8, end = off + 3 + section_len - 4;
    if (end > kTsPacketSize)
      return;
    for (; prog + 4 <= end; prog += 4) {
      int program = (pkt[prog] << 8) | pkt[prog + 1];
      int ppid    = ((pkt[prog + 2] & 0x1f) << 8) | pkt[prog + 3];
      if (program != 0) {
        if (ppid != pmt_pid_) {
          pmt_.clear();
          pmt_acc_.clear();
        }
        pmt_pid_ = ppid;
        break;
      }
    }
    pat_.assign(pkt, pkt + kTsPacketSize);
    return;
  }
  if (pusi && pid != pmt_pid_) {
    for (const auto &es : streams_)
      if (es.pid == pid && es.is_audio()) {
        active_audio_pid_ = pid;
        break;
      }
  }
  if (pmt_pid_ >= 0 && pid == pmt_pid_) {
    if (pusi) {
      if (pmt_acc_.size() > kTsPacketSize) {
        pmt_ = pmt_acc_;  // previous multi-packet section is complete
        parse_pmt(pmt_);
      }
      pmt_acc_.assign(pkt, pkt + kTsPacketSize);
    } else if (!pmt_acc_.empty()) {
      if (pmt_acc_.size() < kMaxPmtPackets * kTsPacketSize)
        pmt_acc_.insert(pmt_acc_.end(), pkt, pkt + kTsPacketSize);
      else
        pmt_acc_.clear();  // no PMT: wait for the next one to start
    }
    // single packet PMT (the common case): complete right away
    if (pusi) {
      size_t off = 4;
      int afc = (pkt[3] >> 4) & 3;
      if (afc == 3)
        off += 1 + pkt[4];
      if (off < kTsPacketSize) {
        off += 1 + pkt[off];
        if (off + 3 <= kTsPacketSize) {
          int section_len = ((pkt[off + 1] & 0x0f) << 8) | pkt[off + 2];
          if (off + 3 + section_len <= kTsPacketSize) {
            pmt_ = pmt_acc_;
            parse_pmt(pmt_);
          }
        }
      }
    }
  }
}

void TsPsiCache::parse_pmt(const std::vector<uint8_t> &pkts)
{
  // Reassemble the section payload from the collected packets.
  std::vector<uint8_t> sec;
  for (size_t o = 0; o + kTsPacketSize <= pkts.size(); o += kTsPacketSize) {
    const uint8_t *pkt = &pkts[o];
    int afc = (pkt[3] >> 4) & 3;
    size_t off = 4;
    if (afc == 0 || afc == 2)
      continue;
    if (afc == 3)
      off += 1 + pkt[4];
    if (o == 0) {
      if (off >= kTsPacketSize)
        return;
      off += 1 + pkt[off];  // pointer field
    }
    if (off < kTsPacketSize)
      sec.insert(sec.end(), pkt + off, pkt + kTsPacketSize);
  }
  if (sec.size() < 12 || sec[0] != 0x02)
    return;
  size_t section_len = ((sec[1] & 0x0f) << 8) | sec[2];
  size_t end = 3 + section_len;
  if (end > sec.size() || end < 16)
    return;
  end -= 4;  // CRC
  size_t pil = ((sec[10] & 0x0f) << 8) | sec[11];
  size_t p = 12 + pil;
  std::vector<EsInfo> list;
  while (p + 5 <= end) {
    EsInfo es;
    es.stream_type = sec[p];
    es.pid = ((sec[p + 1] & 0x1f) << 8) | sec[p + 2];
    size_t eil = ((sec[p + 3] & 0x0f) << 8) | sec[p + 4];
    const uint8_t *d = &sec[p + 5];
    // private stream: identify AC-3 / E-AC-3 / AAC by descriptor
    if (es.stream_type == 0x06) {
      for (size_t q = 0; q + 2 <= eil && p + 5 + q + 2 <= end; q += 2 + d[q + 1]) {
        uint8_t tag = d[q];
        if (tag == 0x6a) es.stream_type = 0x81;       // AC-3 descriptor
        else if (tag == 0x7a) es.stream_type = 0x87;  // enhanced AC-3
        else if (tag == 0x7c) es.stream_type = 0x0f;  // AAC
      }
    }
    list.push_back(es);
    p += 5 + eil;
  }
  streams_ = std::move(list);
}

std::vector<uint8_t> TsPsiCache::psi() const
{
  if (pat_.empty() || pmt_.empty())
    return {};
  std::vector<uint8_t> out(pat_);
  out.insert(out.end(), pmt_.begin(), pmt_.end());
  return out;
}

} // namespace vdrfe
