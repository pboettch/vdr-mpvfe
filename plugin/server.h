// SPDX-License-Identifier: GPL-2.0-or-later
//
// Network side of the mpvfe plugin: the xineliboutput remote protocol
// (docs/protocol.md) over TCP, plus the CLOCK and PACE extensions
// (docs/server-plugin.md).
//
// One thread does all socket I/O with poll(); the device (VDR's threads)
// only queues lines and data and waits for replies, so a slow client never
// blocks VDR on a socket.
#pragma once

#include "clock.h"
#include "stream_header.h"

#include <vdr/thread.h>
#include <vdr/tools.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mpvfe {

struct ServerConfig {
  int port = 37890;
  std::string bind_address;     // empty: all interfaces
  int max_clients = 10;
  bool discovery = true;
  std::string allowed_hosts;    // file; missing: VDR's svdrphosts.conf
  int pace_ms = 3000;           // PACE: read-ahead limit in playing time
  int pace_pictures = 8;        // PACE in I-frame trick play
  size_t queue_bytes = 2 * 1024 * 1024;  // per client data queue (as xineliboutput)
  // --clock-client: addresses (IPv4, network order) whose CLOCK reports
  // count first; the first such client connected, else the first one
  std::vector<uint32_t> clock_hosts;
};

class cServer : public cThread {
public:
  explicit cServer(const ServerConfig &cfg);
  ~cServer() override;

  bool Listen();
  void Shutdown();

  // Called in the server thread when a client finished its configuration
  // (the device then re-sends the OSD).
  std::function<void()> OnClientReady;

  // ---- From the device (any thread) ----
  // A control line for every client (without CRLF).
  void Control(const std::string &line);
  // A control line that must be applied in stream order: on the data
  // connection (and, for DISCARD, also on the control connection).
  void ControlInBand(const std::string &line);
  // Lines that describe the current state; re-sent to clients that ask
  // for their configuration (CONFIG).
  void SetState(const std::string &key, const std::string &line);

  // Stream data (TS or PES) for every client.
  void Play(const uint8_t *data, size_t len);
  // A TS packet of the PAT or a PMT, for clients that connect mid-stream
  // (sent first on their data connection).
  void SetHeader(const uint8_t *ts, bool pat);
  void ClearHeader();

  uint64_t StreamPos();
  int Frames();
  // State for SVDRP "PLUG mpvfe STAT" (debugging and tests).
  std::string Stat();

  // TOKEN + command, wait for RESULT. Returns the result, -1 on timeout,
  // without clients, or at once if every client is silent.
  int Rpc(const std::string &cmd, int timeout_ms);
  // GETSTC for clients without CLOCK. -1 on timeout.
  int64_t RequestStc(int timeout_ms);

  bool HasClients();
  bool AllArgbRle();          // every client renders ARGB RLE OSDs
  size_t MaxQueued();         // bytes queued for the slowest client
  bool QueuesEmpty();

  // OSD command (already serialized, "OSDCMD\r\n" + header + palette +
  // data). `argb` is the ARGB RLE variant for clients that announced it,
  // `fallback` the one for the others (may be empty: not sent).
  // An OSD command for every client: `argb` to those that announced ARGB
  // RLE, `raw` to those with ARGB only, `palette` (if not empty) to the
  // others. Size, close and palette commands are the same for all.
  void Osd(const std::vector<uint8_t> &argb, const std::vector<uint8_t> &raw,
           const std::vector<uint8_t> &palette);
  // A ready client without ARGB overlays (needs the palette version).
  bool AnyWithoutArgb();

  // ---- Clock (CLOCK/PACE) ----
  // True if the primary client reports its position (CLOCK).
  bool HasClock();
  bool HasPace();
  void ClockFlush(uint64_t gen);
  void ClockFrameSent(int64_t pts);
  bool ClockContinuesPicture(int64_t pts);
  void ClockIFrames(bool on);
  int64_t ClockStc();
  // PACE: may VDR hand out more data? (normal play: playing time ahead of
  // the picture; I-frame trick play: pictures ahead)
  bool PaceAllows();

  const ServerConfig &Config() const { return cfg_; }

protected:
  void Action() override;

private:
  struct Client {
    int id = -1;
    int ctrl = -1;              // control connection
    int data = -1;              // data connection (TCP)
    bool control_mode = false;  // sent CONTROL
    uint32_t addr = 0;          // peer IPv4 address, network order
    std::string ip;
    bool config_ok = false;     // sent CONFIG
    bool argb_rle = false;      // INFO ARGBOSD RLE
    bool argb = false;          // INFO ARGBOSD (with or without RLE)
    bool ext_clock = false, ext_pace = false;
    std::string inbuf;
    std::string ctrl_out;       // queued control output
    std::deque<std::vector<uint8_t>> data_out;
    size_t data_off = 0;        // bytes of data_out.front() already sent
    size_t data_queued = 0;
    int overflows = 0;
    // Last time the client had no data waiting (queued here or unsent in
    // the kernel) or took some of it (see kStallUs).
    int64_t progress_us = 0;
    int outq = 0;               // unsent bytes in the kernel at the last look
    // Last position it reported (CLOCK or STC): a client whose position
    // moves is alive even when nothing moves on the wire (kStallUs).
    int64_t shown_pts = -1;
    int64_t stc_asked_us = 0;   // last GETSTC sent to ask that
    bool dead = false;          // closed by the server thread
    const char *dead_why = "";
    int64_t since_us = 0;       // when it connected
    // Its picture stood while it held PACE (PaceWatch): not the clock until
    // its picture moves again.
    bool clock_stuck = false;
    ReportMotion motion;
    // It left a request unanswered and has sent nothing since (frozen):
    // requests go out to it, but VDR does not wait for it again.
    bool silent = false;
    int64_t heard_us = 0;       // last time it sent something
    bool ready() const { return ctrl >= 0 && data >= 0 && config_ok && !dead; }
  };
  // A connection that has not said what it is yet.
  struct Pending {
    int fd = -1;
    uint32_t addr = 0;
    std::string ip;
    std::string inbuf;
    std::string out;
    int64_t since_us = 0;       // when it was accepted
  };

  ServerConfig cfg_;
  int listen_fd_ = -1;
  int discovery_fd_ = -1;
  int wake_[2] = {-1, -1};

  std::mutex mtx_;
  std::condition_variable cv_;
  std::vector<std::unique_ptr<Client>> clients_;  // index = client id
  std::vector<Pending> pending_;                  // oldest first
  int remotes_ = 0;              // cRemote objects made for clients' keys
  int64_t accept_after_us_ = 0;  // no descriptors left: not before this
  StreamHeader header_;
  std::map<std::string, std::string> state_;
  std::vector<std::string> state_order_;
  uint64_t stream_pos_ = 0;
  uint64_t dropped_bytes_ = 0;  // data not queued for a client (overflow)
  int frames_ = 0;
  int token_ = 0;
  std::map<int, std::pair<bool, int>> results_;   // token -> (done, value)
  bool stc_waiting_ = false, stc_done_ = false;
  int64_t stc_value_ = -1;
  StreamClock clock_;
  int clock_client_ = -1;       // primary client for CLOCK, -1: none
  PaceWatch pace_watch_;
  // Timing master ("MASTER 1", as xineliboutput): the clock client, else the
  // first ready one. xine frontends (vdr-sxfe) play replay on a fixed clock
  // only as master; the others tune their clock to their buffer fill.
  int master_client_ = -1;

  void Wake();
  void QueueControlLocked(Client &c, const std::string &line);
  void QueueDataLocked(Client &c, uint64_t pos, uint8_t stream, const uint8_t *d, size_t n);
  void CloseClientLocked(int id, const char *why);
  void UpdatePrimaryLocked();

  void Accept();
  void ExpirePendingLocked(int64_t now_us);
  void HandleDiscovery();
  void ReadPending(size_t i);
  void ReadClient(Client &c);
  bool HandleFirstLine(Pending &p, const std::string &line);  // true: consumed fd
  void HandleLine(Client &c, const std::string &line);
  void HandleKey(const std::string &arg);
  void SendConfigLocked(Client &c);
  bool FlushOut(int fd, std::string &out);
  bool FlushData(Client &c);
  // Has data waited for this client for kStallUs without it taking any,
  // or its position moving?
  bool Stalled(Client &c, int64_t now_us);
  void NotePositionLocked(Client &c, int64_t pts);
  bool HostAllowed(int fd);
};

int64_t NowUs();

} // namespace mpvfe
