// SPDX-License-Identifier: GPL-2.0-or-later
#include "server.h"

#include <vdr/config.h>
#include <vdr/plugin.h>
#include <vdr/remote.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/sockios.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstring>
#include <sstream>

#ifndef MPVFE_RELEASE
#define MPVFE_RELEASE "dev"
#endif

namespace mpvfe {

int64_t NowUs()
{
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace {

constexpr size_t kMaxLine = 4096;
constexpr size_t kMaxCtrlOut = 16 * 1024 * 1024;   // OSD bitmaps included
constexpr int kMaxOverflows = 100;
// A client that takes none of its waiting data for this long is frozen
// (suspended machine, hung process): it is closed. In replay VDR waits for
// every client's queue, so one such client stopped replay for all of them.
// vdr-mpvfe reconnects by itself.
constexpr int64_t kStallUs = 10 * 1000000;
// Connections that say nothing: one without its first line is closed after
// this long, and more than kMaxPending wait at most (the oldest goes). Each
// takes a descriptor, and VDR needs those for its recordings.
constexpr int64_t kPendingUs = 10 * 1000000;
constexpr size_t kMaxPending = 16;
// A client that never opens its data connection takes one of the client
// slots; clients open it right after the greeting.
constexpr int64_t kNoDataUs = 30 * 1000000;
// Remote names clients may use in "KEY <remote> <key>" (XKeySym, KBD, LIRC
// and the like). VDR keeps a remote until it ends.
constexpr int kMaxRemotes = 16;
// The protocol version clients check for (vdr-sxfe warns on a mismatch).
constexpr const char *kProtocolName = "xineliboutput-2.3.0";
constexpr uint8_t kStreamVdr = 0x00, kStreamControl = 0xff;

const char kDiscoveryHead[] = "VDR xineliboutput DISCOVERY 1.0\r\n";

bool starts_with(const std::string &s, const char *p)
{
  return s.compare(0, strlen(p), p) == 0;
}

void set_nonblock(int fd)
{
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

// A remote that lets the plugin put key codes (cRemote::Put is protected).
class cNetRemote : public cRemote {
public:
  explicit cNetRemote(const char *name) : cRemote(name) {}
  bool PutCode(const char *code, bool repeat, bool release) { return Put(code, repeat, release); }
};

} // namespace

cServer::cServer(const ServerConfig &cfg) : cThread("mpvfe server"), cfg_(cfg)
{
  clients_.resize(std::max(1, cfg_.max_clients));
}

cServer::~cServer()
{
  Shutdown();
}

bool cServer::Listen()
{
  if (pipe(wake_) < 0) {
    esyslog("mpvfe: pipe: %m");
    return false;
  }
  set_nonblock(wake_[0]);
  set_nonblock(wake_[1]);

  listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    esyslog("mpvfe: socket: %m");
    return false;
  }
  int one = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(cfg_.port);
  sa.sin_addr.s_addr = htonl(INADDR_ANY);
  if (!cfg_.bind_address.empty() && inet_pton(AF_INET, cfg_.bind_address.c_str(), &sa.sin_addr) != 1) {
    esyslog("mpvfe: invalid address %s", cfg_.bind_address.c_str());
    return false;
  }
  if (bind(listen_fd_, (sockaddr *)&sa, sizeof(sa)) < 0 || listen(listen_fd_, 8) < 0) {
    esyslog("mpvfe: cannot listen on port %d: %m", cfg_.port);
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  set_nonblock(listen_fd_);

  if (cfg_.discovery) {
    discovery_fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (discovery_fd_ >= 0) {
      setsockopt(discovery_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
      setsockopt(discovery_fd_, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
      sockaddr_in da{};
      da.sin_family = AF_INET;
      da.sin_port = htons(37890);
      da.sin_addr.s_addr = htonl(INADDR_ANY);
      if (bind(discovery_fd_, (sockaddr *)&da, sizeof(da)) < 0) {
        isyslog("mpvfe: discovery disabled (port 37890/udp: %m)");
        close(discovery_fd_);
        discovery_fd_ = -1;
      } else {
        set_nonblock(discovery_fd_);
      }
    }
  }
  isyslog("mpvfe: listening on port %d", cfg_.port);
  Start();
  return true;
}

void cServer::Shutdown()
{
  if (Running()) {
    Cancel(-1);
    Wake();
    Cancel(3);
  }
  std::lock_guard<std::mutex> lk(mtx_);
  for (size_t i = 0; i < clients_.size(); i++)
    if (clients_[i])
      CloseClientLocked(int(i), "shutdown");
  for (auto &p : pending_)
    close(p.fd);
  pending_.clear();
  for (int *fd : {&listen_fd_, &discovery_fd_, &wake_[0], &wake_[1]})
    if (*fd >= 0) {
      close(*fd);
      *fd = -1;
    }
  cv_.notify_all();
}

void cServer::Wake()
{
  if (wake_[1] >= 0) {
    char c = 0;
    if (write(wake_[1], &c, 1) < 0) {
      // pipe full: the thread is awake anyway
    }
  }
}

// ---------------------------------------------------------------- queues

void cServer::QueueControlLocked(Client &c, const std::string &line)
{
  c.ctrl_out += line;
  c.ctrl_out += "\r\n";
}

void cServer::QueueDataLocked(Client &c, uint64_t pos, uint8_t stream, const uint8_t *d, size_t n)
{
  std::vector<uint8_t> f(13 + n);
  for (int i = 0; i < 8; i++)
    f[i] = uint8_t(pos >> (56 - 8 * i));
  f[8] = uint8_t(n >> 24);
  f[9] = uint8_t(n >> 16);
  f[10] = uint8_t(n >> 8);
  f[11] = uint8_t(n);
  f[12] = stream;
  if (n)
    memcpy(f.data() + 13, d, n);
  c.data_queued += f.size();
  c.data_out.push_back(std::move(f));
}

void cServer::Control(const std::string &line)
{
  std::lock_guard<std::mutex> lk(mtx_);
  for (auto &c : clients_)
    if (c && c->ready())
      QueueControlLocked(*c, line);
  Wake();
}

void cServer::ControlInBand(const std::string &line)
{
  std::lock_guard<std::mutex> lk(mtx_);
  std::string s = line + "\r\n";
  for (auto &c : clients_)
    if (c && c->ready())
      QueueDataLocked(*c, ~uint64_t(0), kStreamControl, (const uint8_t *)s.c_str(), s.size() + 1);
  Wake();
}

void cServer::SetState(const std::string &key, const std::string &line)
{
  std::lock_guard<std::mutex> lk(mtx_);
  if (!state_.count(key))
    state_order_.push_back(key);
  state_[key] = line;
}

void cServer::Play(const uint8_t *data, size_t len)
{
  std::lock_guard<std::mutex> lk(mtx_);
  bool any = false;
  for (auto &c : clients_) {
    if (!c || !c->ready())
      continue;
    any = true;
    if (c->data_queued > 4 * cfg_.queue_bytes) {
      // Live TV does not wait for slow clients (VDR cannot either).
      if (++c->overflows == 1 || c->overflows % 50 == 0)
        isyslog("mpvfe: client %d: queue overflow, data dropped", c->id);
      if (c->overflows > kMaxOverflows) {
        c->dead = true;
        c->dead_why = "too many queue overflows";
      }
      dropped_bytes_ += len;
      continue;
    }
    c->overflows = 0;
    QueueDataLocked(*c, stream_pos_, kStreamVdr, data, len);
  }
  if (any) {
    stream_pos_ += len;
    frames_++;
  }
  Wake();
}

void cServer::SetHeader(const uint8_t *ts, bool pat)
{
  std::lock_guard<std::mutex> lk(mtx_);
  if (pat)
    header_.pat(ts);
  else
    header_.pmt(ts);
}

void cServer::ClearHeader()
{
  std::lock_guard<std::mutex> lk(mtx_);
  header_.clear();
}

uint64_t cServer::StreamPos()
{
  std::lock_guard<std::mutex> lk(mtx_);
  return stream_pos_;
}

int cServer::Frames()
{
  std::lock_guard<std::mutex> lk(mtx_);
  return frames_;
}

std::string cServer::Stat()
{
  std::lock_guard<std::mutex> lk(mtx_);
  std::string s = "stream " + std::to_string(stream_pos_) + " bytes, " +
                  std::to_string(frames_) + " writes, dropped " +
                  std::to_string(dropped_bytes_) + " bytes, clock client " +
                  std::to_string(clock_client_) + ", master " + std::to_string(master_client_);
  for (auto &c : clients_)
    if (c)
      s += "\nclient " + std::to_string(c->id) + " " + c->ip +
           (c->ready() ? " ready" : " connecting") +
           ", queued " + std::to_string(c->data_queued) + " bytes" +
           (c->ext_clock ? ", CLOCK" : "") + (c->ext_pace ? ", PACE" : "") +
           (c->clock_stuck ? ", stuck" : "");
  return s;
}

bool cServer::HasClients()
{
  std::lock_guard<std::mutex> lk(mtx_);
  for (auto &c : clients_)
    if (c && c->ready())
      return true;
  return false;
}

bool cServer::AllArgbRle()
{
  std::lock_guard<std::mutex> lk(mtx_);
  bool any = false;
  for (auto &c : clients_)
    if (c && c->ctrl >= 0 && c->control_mode) {
      if (!c->argb_rle)
        return false;
      any = true;
    }
  return any;
}

size_t cServer::MaxQueued()
{
  std::lock_guard<std::mutex> lk(mtx_);
  size_t m = 0;
  for (auto &c : clients_)
    if (c && c->ready())
      m = std::max(m, c->data_queued);
  return m;
}

bool cServer::QueuesEmpty()
{
  return MaxQueued() == 0;
}

bool cServer::AnyWithoutArgb()
{
  std::lock_guard<std::mutex> lk(mtx_);
  for (auto &c : clients_)
    if (c && c->ready() && !c->argb)
      return true;
  return false;
}

void cServer::Osd(const std::vector<uint8_t> &argb, const std::vector<uint8_t> &raw,
                  const std::vector<uint8_t> &palette)
{
  std::lock_guard<std::mutex> lk(mtx_);
  for (auto &c : clients_) {
    if (!c || !c->ready())
      continue;
    const std::vector<uint8_t> &v = c->argb_rle ? argb : c->argb ? raw : palette;
    if (v.empty())
      continue;
    if (c->ctrl_out.size() > kMaxCtrlOut) {
      isyslog("mpvfe: client %d: control queue full, OSD update dropped", c->id);
      continue;
    }
    c->ctrl_out.append((const char *)v.data(), v.size());
  }
  Wake();
}

int cServer::Rpc(const std::string &cmd, int timeout_ms)
{
  std::unique_lock<std::mutex> lk(mtx_);
  bool any = false, answers = false;
  for (auto &c : clients_)
    if (c && c->ready()) {
      any = true;
      answers = answers || !c->silent;
    }
  if (!any)
    return -1;
  int64_t asked_us = NowUs();
  int t = token_ = (token_ + 1) & 0xffff;
  results_[t] = {false, -1};
  for (auto &c : clients_)
    if (c && c->ready()) {
      QueueControlLocked(*c, "TOKEN " + std::to_string(t));
      QueueControlLocked(*c, cmd);
    }
  Wake();
  if (answers)
    cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return results_[t].first; });
  auto r = results_[t];
  results_.erase(t);
  if (!r.first && answers) {
    dsyslog("mpvfe: no reply to %s within %d ms", cmd.c_str(), timeout_ms);
    // VDR's thread waited for nothing. A client that is only slow sends
    // something soon (its reply, CLOCK lines) and counts again.
    for (auto &c : clients_)
      if (c && c->ready() && c->heard_us < asked_us)
        c->silent = true;
  }
  return r.first ? r.second : -1;
}

int64_t cServer::RequestStc(int timeout_ms)
{
  std::unique_lock<std::mutex> lk(mtx_);
  bool any = false;
  for (auto &c : clients_)
    if (c && c->ready()) {
      QueueControlLocked(*c, "GETSTC");
      any = true;
    }
  if (!any)
    return -1;
  stc_waiting_ = true;
  stc_done_ = false;
  Wake();
  cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return stc_done_; });
  stc_waiting_ = false;
  return stc_done_ ? stc_value_ : -1;
}

// ---------------------------------------------------------------- clock

void cServer::UpdatePrimaryLocked()
{
  // the clock: the first ready CLOCK client from a --clock-client
  // address, else the first ready CLOCK client
  int primary = -1;
  for (int pass = 0; pass < 2 && primary < 0; pass++)
    for (auto &c : clients_)
      if (c && c->ready() && c->ext_clock && !c->clock_stuck &&
          (pass == 1 || std::find(cfg_.clock_hosts.begin(), cfg_.clock_hosts.end(), c->addr) !=
                            cfg_.clock_hosts.end())) {
        primary = c->id;
        break;
      }
  if (primary != clock_client_) {
    clock_client_ = primary;
    clock_.new_client(NowUs());
    pace_watch_.reset();
    isyslog("mpvfe: clock from client %d", primary);
  }
  int master = primary;
  for (auto &c : clients_)
    if (master < 0 && c && c->ready())
      master = c->id;
  if (master != master_client_) {
    if (master_client_ >= 0 && clients_[master_client_])
      QueueControlLocked(*clients_[master_client_], "MASTER 0");
    if (master >= 0)
      QueueControlLocked(*clients_[master], "MASTER 1");
    master_client_ = master;
    Wake();
  }
}

bool cServer::HasClock()
{
  std::lock_guard<std::mutex> lk(mtx_);
  return clock_client_ >= 0;
}

bool cServer::HasPace()
{
  std::lock_guard<std::mutex> lk(mtx_);
  return clock_client_ >= 0 && clients_[clock_client_] && clients_[clock_client_]->ext_pace;
}

void cServer::ClockFlush(uint64_t gen)
{
  std::lock_guard<std::mutex> lk(mtx_);
  clock_.flush(gen, NowUs());
}

void cServer::ClockFrameSent(int64_t pts)
{
  std::lock_guard<std::mutex> lk(mtx_);
  clock_.frame_sent(pts);
}

bool cServer::ClockContinuesPicture(int64_t pts)
{
  std::lock_guard<std::mutex> lk(mtx_);
  return clock_.continues_picture(pts);
}

void cServer::ClockIFrames(bool on)
{
  std::lock_guard<std::mutex> lk(mtx_);
  clock_.set_iframes(on);
}

int64_t cServer::ClockStc()
{
  std::lock_guard<std::mutex> lk(mtx_);
  return clock_.stc(NowUs());
}

bool cServer::PaceAllows()
{
  std::lock_guard<std::mutex> lk(mtx_);
  if (clock_client_ < 0 || !clients_[clock_client_] || !clients_[clock_client_]->ext_pace)
    return true;  // also with --pace=0: PACE is not offered then
  int64_t now = NowUs();
  bool allows = clock_.iframes() ? clock_.ahead_pictures() < cfg_.pace_pictures
                                 : clock_.ahead_ticks(now) < int64_t(cfg_.pace_ms) * 90;
  if (!pace_watch_.held(allows, now))
    return allows;
  // The clock client reads its data but its picture stands (no report at
  // all before its first picture): it would hold every client for good.
  Client &c = *clients_[clock_client_];
  c.clock_stuck = true;
  esyslog("mpvfe: client %d (%s) showed no progress for %d s, clock from another client",
          c.id, c.ip.c_str(), int(PaceWatch::kStuckUs / 1000000));
  UpdatePrimaryLocked();
  return true;
}

// ---------------------------------------------------------------- thread

void cServer::Action()
{
  std::vector<pollfd> fds;
  enum Kind { kWake, kListen, kDiscovery, kPending, kCtrl, kData };
  std::vector<std::pair<Kind, int>> what;

  while (Running()) {
    fds.clear();
    what.clear();
    auto add = [&](int fd, short ev, Kind k, int idx) {
      fds.push_back(pollfd{fd, ev, 0});
      what.emplace_back(k, idx);
    };
    {
      std::lock_guard<std::mutex> lk(mtx_);
      int64_t now = NowUs();
      ExpirePendingLocked(now);
      add(wake_[0], POLLIN, kWake, 0);
      if (listen_fd_ >= 0 && now >= accept_after_us_)
        add(listen_fd_, POLLIN, kListen, 0);
      if (discovery_fd_ >= 0)
        add(discovery_fd_, POLLIN, kDiscovery, 0);
      for (size_t i = 0; i < pending_.size(); i++)
        add(pending_[i].fd, POLLIN | (pending_[i].out.empty() ? 0 : POLLOUT), kPending, int(i));
      for (auto &c : clients_) {
        if (!c)
          continue;
        if (!c->dead && c->data >= 0 && Stalled(*c, now)) {
          c->dead = true;
          c->dead_why = "took none of its data for 10 s, closed";
        }
        if (!c->dead && c->data < 0 && now - c->since_us > kNoDataUs) {
          c->dead = true;
          c->dead_why = "no data connection for 30 s, closed";
        }
        if (c->dead) {
          CloseClientLocked(c->id, c->dead_why);
          continue;
        }
        add(c->ctrl, POLLIN | (c->ctrl_out.empty() ? 0 : POLLOUT), kCtrl, c->id);
        if (c->data >= 0)
          add(c->data, POLLIN | (c->data_out.empty() ? 0 : POLLOUT), kData, c->id);
      }
    }
    int n = poll(fds.data(), fds.size(), 100);
    if (n < 0) {
      if (errno != EINTR)
        esyslog("mpvfe: poll: %m");
      continue;
    }
    if (n == 0)
      continue;

    // Pending connections first (indexes change when one is taken over).
    for (size_t i = fds.size(); i-- > 0;) {
      if (!fds[i].revents || what[i].first != kPending)
        continue;
      Pending &p = pending_[what[i].second];
      if (fds[i].revents & POLLOUT)
        FlushOut(p.fd, p.out);
      ReadPending(what[i].second);
    }
    for (size_t i = 0; i < fds.size(); i++) {
      short re = fds[i].revents;
      if (!re)
        continue;
      int idx = what[i].second;
      switch (what[i].first) {
      case kWake: {
        char buf[256];
        while (read(wake_[0], buf, sizeof(buf)) > 0) {
        }
        break;
      }
      case kListen:
        Accept();
        break;
      case kDiscovery:
        HandleDiscovery();
        break;
      case kPending:
        break;
      case kCtrl: {
        Client *c = clients_[idx].get();
        if (!c || c->ctrl != fds[i].fd)
          break;
        if (re & POLLOUT) {
          std::lock_guard<std::mutex> lk(mtx_);
          if (!FlushOut(c->ctrl, c->ctrl_out)) {
            CloseClientLocked(idx, "control write failed");
            break;
          }
        }
        if (re & (POLLIN | POLLHUP | POLLERR))
          ReadClient(*c);
        break;
      }
      case kData: {
        Client *c = clients_[idx].get();
        if (!c || c->data != fds[i].fd)
          break;
        std::lock_guard<std::mutex> lk(mtx_);
        if (re & POLLOUT) {
          if (!FlushData(*c)) {
            CloseClientLocked(idx, "data write failed");
            break;
          }
        }
        if (re & (POLLIN | POLLHUP | POLLERR)) {
          char buf[512];
          ssize_t r = recv(c->data, buf, sizeof(buf), 0);
          if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR))
            CloseClientLocked(idx, "data connection closed");
        }
        break;
      }
      }
    }
  }
}

bool cServer::Stalled(Client &c, int64_t now_us)
{
  // Data the client has not read yet may all be in the kernel: PACE lets
  // VDR hand out only 3 s, which fit into the socket buffer.
  int outq = 0;
  if (ioctl(c.data, SIOCOUTQ, &outq) < 0)
    outq = 0;
  bool waiting = !c.data_out.empty() || outq > 0;
  // Paused, a client does not read: its data waits for good.
  auto trick = state_.find("trick");
  bool paused = trick != state_.end() && trick->second == "TRICKSPEED 0";
  if (!waiting || paused || outq < c.outq || c.progress_us == 0)  // 0: just connected
    c.progress_us = now_us;
  c.outq = outq;
  // A client that plays with full buffers takes data only as fast as it
  // plays, and TCP reopens its window only once much of the receive buffer
  // is free: on a radio replay (no video, so no PACE) nothing moved on the
  // wire for more than 10 s. Its position moves; CLOCK clients report it,
  // the others are asked.
  if (waiting && !c.ext_clock && now_us - c.progress_us > kStallUs / 2 &&
      now_us - c.stc_asked_us >= 1000000) {
    QueueControlLocked(c, "GETSTC");
    c.stc_asked_us = now_us;
  }
  return waiting && now_us - c.progress_us > kStallUs;
}

void cServer::NotePositionLocked(Client &c, int64_t pts)
{
  if (c.shown_pts >= 0 && pts != c.shown_pts)
    c.progress_us = NowUs();
  c.shown_pts = pts;
}

bool cServer::FlushOut(int fd, std::string &out)
{
  while (!out.empty()) {
    ssize_t w = send(fd, out.data(), out.size(), MSG_NOSIGNAL);
    if (w < 0)
      return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    out.erase(0, size_t(w));
  }
  return true;
}

bool cServer::FlushData(Client &c)
{
  while (!c.data_out.empty()) {
    auto &f = c.data_out.front();
    ssize_t w = send(c.data, f.data() + c.data_off, f.size() - c.data_off, MSG_NOSIGNAL);
    if (w < 0)
      return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    c.data_off += size_t(w);
    if (w > 0)
      c.progress_us = NowUs();
    if (c.data_off == f.size()) {
      c.data_queued -= f.size();
      c.data_out.pop_front();
      c.data_off = 0;
    }
  }
  return true;
}

bool cServer::HostAllowed(int fd)
{
  sockaddr_in sa{};
  socklen_t len = sizeof(sa);
  if (getpeername(fd, (sockaddr *)&sa, &len) < 0 || sa.sin_family != AF_INET)
    return false;
  std::string file = cfg_.allowed_hosts;
  if (file.empty())
    file = std::string(cPlugin::ConfigDirectory("mpvfe")) + "/allowed_hosts.conf";
  if (access(file.c_str(), R_OK) == 0) {
    cSVDRPhosts hosts;
    if (hosts.Load(file.c_str(), true, true))
      return hosts.Acceptable(sa.sin_addr.s_addr);
    return false;
  }
  return SVDRPhosts.Acceptable(sa.sin_addr.s_addr);
}

void cServer::Accept()
{
  for (;;) {
    sockaddr_in sa{};
    socklen_t len = sizeof(sa);
    int fd = accept(listen_fd_, (sockaddr *)&sa, &len);
    if (fd < 0) {
      if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
        // The connection keeps waiting, so poll() would return at once.
        esyslog("mpvfe: accept: %m");
        accept_after_us_ = NowUs() + 1000000;
      }
      return;
    }
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof(ip));
    if (!HostAllowed(fd)) {
      isyslog("mpvfe: connection from %s not allowed", ip);
      const char *msg = "Access denied.\r\n";
      if (send(fd, msg, strlen(msg), MSG_NOSIGNAL) < 0) {
      }
      close(fd);
      continue;
    }
    set_nonblock(fd);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    dsyslog("mpvfe: connection from %s", ip);
    std::lock_guard<std::mutex> lk(mtx_);
    Pending p;
    p.fd   = fd;
    p.addr = sa.sin_addr.s_addr;
    p.ip   = ip;
    p.since_us = NowUs();
    pending_.push_back(std::move(p));
    if (pending_.size() > kMaxPending)
      ExpirePendingLocked(p.since_us);
  }
}

// Closes connections without a first line: too old, or too many.
void cServer::ExpirePendingLocked(int64_t now_us)
{
  while (!pending_.empty() && (pending_.size() > kMaxPending ||
                               now_us - pending_.front().since_us > kPendingUs)) {
    dsyslog("mpvfe: connection from %s said nothing, closed", pending_.front().ip.c_str());
    close(pending_.front().fd);
    pending_.erase(pending_.begin());
  }
}

void cServer::ReadPending(size_t i)
{
  char buf[1024];
  ssize_t r = recv(pending_[i].fd, buf, sizeof(buf), 0);
  if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
    close(pending_[i].fd);
    pending_.erase(pending_.begin() + i);
    return;
  }
  if (r < 0)
    return;
  pending_[i].inbuf.append(buf, size_t(r));
  size_t eol = pending_[i].inbuf.find("\r\n");
  if (eol == std::string::npos) {
    if (pending_[i].inbuf.size() > kMaxLine) {
      close(pending_[i].fd);
      pending_.erase(pending_.begin() + i);
    }
    return;
  }
  std::string line = pending_[i].inbuf.substr(0, eol);
  Pending p = pending_[i];
  p.inbuf.erase(0, eol + 2);
  pending_.erase(pending_.begin() + i);
  if (!HandleFirstLine(p, line))
    close(p.fd);
}

// The first line of a new connection: CONTROL (a new client) or DATA (the
// data connection of a client).
bool cServer::HandleFirstLine(Pending &p, const std::string &line)
{
  std::lock_guard<std::mutex> lk(mtx_);
  if (starts_with(line, "CONTROL")) {
    size_t id = 0;
    while (id < clients_.size() && clients_[id])
      id++;
    if (id == clients_.size()) {
      const char *msg = "Server busy.\r\n";
      if (send(p.fd, msg, strlen(msg), MSG_NOSIGNAL) < 0) {
      }
      isyslog("mpvfe: too many clients");
      return false;
    }
    auto c = std::make_unique<Client>();
    c->id = int(id);
    c->ctrl = p.fd;
    c->addr = p.addr;
    c->ip = p.ip;
    c->control_mode = true;
    c->since_us = NowUs();
    c->inbuf = p.inbuf;
    int one = 1;
    setsockopt(p.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    // "xineliboutput-<version>" is what clients check; EXT offers the
    // extensions of docs/server-plugin.md.
    QueueControlLocked(*c, std::string("VDR-") + VDRVERSION + " " + kProtocolName +
                               " mpvfe-" MPVFE_RELEASE " OSDSTREAM READY EXT");
    QueueControlLocked(*c, "CLIENT-ID " + std::to_string(id));
    isyslog("mpvfe: client %zu connected", id);
    clients_[id] = std::move(c);
    Wake();
    return true;
  }
  if (starts_with(line, "DATA ")) {
    int id = -1;
    if (sscanf(line.c_str() + 5, "%d", &id) != 1 || id < 0 || id >= int(clients_.size()) ||
        !clients_[id]) {
      std::string msg = "TCP: Error in request (ClientId).\r\n";
      if (send(p.fd, msg.data(), msg.size(), MSG_NOSIGNAL) < 0) {
      }
      return false;
    }
    Client &c = *clients_[id];
    // First the answer: a connection that was reset meanwhile is closed by
    // the caller and must not become the client's. Its number would then
    // belong to the next file VDR opens.
    std::string ok = "DATA\r\n";
    if (send(p.fd, ok.data(), ok.size(), MSG_NOSIGNAL) != ssize_t(ok.size()))
      return false;
    if (c.data >= 0)
      close(c.data);
    c.data = p.fd;
    c.data_out.clear();
    c.data_off = 0;
    c.data_queued = 0;
    const std::vector<uint8_t> &header = header_.data();
    if (!header.empty())
      QueueDataLocked(c, 0, kStreamVdr, header.data(), header.size());
    UpdatePrimaryLocked();
    Wake();
    return true;
  }
  // Other transports (PIPE, RTP, UDP) and streaming (HTTP, RTSP) are not
  // offered; xineliboutput's answers make clients fall back to TCP.
  std::string word = line.substr(0, line.find(' '));
  std::string msg = word + ": not supported.\r\n";
  if (send(p.fd, msg.data(), msg.size(), MSG_NOSIGNAL) < 0) {
  }
  return false;
}

void cServer::ReadClient(Client &c)
{
  char buf[4096];
  ssize_t r = recv(c.ctrl, buf, sizeof(buf), 0);
  if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
    std::lock_guard<std::mutex> lk(mtx_);
    CloseClientLocked(c.id, "closed the connection");
    return;
  }
  if (r < 0)
    return;
  {
    std::lock_guard<std::mutex> lk(mtx_);
    c.heard_us = NowUs();
    c.silent = false;
  }
  c.inbuf.append(buf, size_t(r));
  int id = c.id;
  size_t eol;
  while (clients_[id] && (eol = c.inbuf.find("\r\n")) != std::string::npos) {
    std::string line = c.inbuf.substr(0, eol);
    c.inbuf.erase(0, eol + 2);
    HandleLine(c, line);
  }
  if (clients_[id] && c.inbuf.size() > kMaxLine) {
    std::lock_guard<std::mutex> lk(mtx_);
    CloseClientLocked(id, "line too long");
  }
}

void cServer::HandleLine(Client &c, const std::string &line)
{
  if (starts_with(line, "STC ")) {
    int64_t pts = -1;
    if (sscanf(line.c_str() + 4, "%" SCNd64, &pts) == 1) {
      std::lock_guard<std::mutex> lk(mtx_);
      NotePositionLocked(c, pts);
      if (stc_waiting_ && !stc_done_) {
        stc_value_ = pts;
        stc_done_ = true;
        cv_.notify_all();
      }
    }
  } else if (starts_with(line, "CLOCK ")) {
    unsigned long long gen = 0;
    long long pts = 0, age = 0;
    int speed = 0;
    if (sscanf(line.c_str() + 6, "%llu %lld %d %lld", &gen, &pts, &speed, &age) == 4) {
      std::lock_guard<std::mutex> lk(mtx_);
      NotePositionLocked(c, pts);
      if (c.motion.report(gen, pts) && c.clock_stuck) {
        c.clock_stuck = false;
        isyslog("mpvfe: client %d (%s) plays again", c.id, c.ip.c_str());
        UpdatePrimaryLocked();
      }
      if (c.id == clock_client_)
        clock_.report(gen, pts, speed, age, NowUs());
    }
  } else if (starts_with(line, "RESULT ")) {
    int token = -1, value = -1;
    if (sscanf(line.c_str() + 7, "%d %d", &token, &value) == 2) {
      std::lock_guard<std::mutex> lk(mtx_);
      auto it = results_.find(token);
      if (it != results_.end() && !it->second.first) {
        it->second = {true, value};
        cv_.notify_all();
      }
    }
  } else if (starts_with(line, "KEY ")) {
    HandleKey(line.substr(4));
  } else if (line == "EXT" || starts_with(line, "EXT ")) {
    // Extensions the client asks for; the answer lists the enabled ones.
    std::istringstream in(line.substr(3));
    std::string w, on;
    std::lock_guard<std::mutex> lk(mtx_);
    while (in >> w) {
      if (w == "CLOCK")
        c.ext_clock = true;
      else if (w == "PACE" && cfg_.pace_ms > 0)
        c.ext_pace = true;
      else
        continue;
      on += " " + w;
    }
    c.ext_pace = c.ext_pace && c.ext_clock;  // PACE needs the client's clock
    if (!c.ext_pace && on.find("PACE") != std::string::npos)
      on.erase(on.find(" PACE"), 5);
    QueueControlLocked(c, "EXT" + on);
    UpdatePrimaryLocked();
    Wake();
  } else if (starts_with(line, "CONFIG")) {
    {
      std::lock_guard<std::mutex> lk(mtx_);
      c.config_ok = true;
      SendConfigLocked(c);
      UpdatePrimaryLocked();
      Wake();
    }
    if (OnClientReady)
      OnClientReady();
  } else if (starts_with(line, "INFO ")) {
    if (starts_with(line, "INFO ARGBOSD")) {
      std::lock_guard<std::mutex> lk(mtx_);
      c.argb = true;
      c.argb_rle = c.argb_rle || starts_with(line, "INFO ARGBOSD RLE");
    }
  } else if (starts_with(line, "CLOSE")) {
    std::lock_guard<std::mutex> lk(mtx_);
    CloseClientLocked(c.id, "closed");
  } else if (starts_with(line, "PIPE") || starts_with(line, "RTP") || starts_with(line, "UDP")) {
    std::string word = line.substr(0, line.find(' '));
    std::lock_guard<std::mutex> lk(mtx_);
    QueueControlLocked(c, word + ": " + word + " transport not supported.");
    Wake();
  }
  // GRAB, ENDOFSTREAM and other lines are not used.
}

void cServer::SendConfigLocked(Client &c)
{
  for (auto &k : state_order_)
    QueueControlLocked(c, state_[k]);
  // as xineliboutput's defaults: xine frontends (vdr-sxfe) follow the
  // server's pace in live TV with "Sync"
  QueueControlLocked(c, "SCR Sync 90000");
  QueueControlLocked(c, "CONFIG END");
  QueueControlLocked(c, "CLEAR");
  // The stream generation (DISCARD position) this client starts in: it
  // missed the DISCARD, and its CLOCK reports must name it.
  if (c.ext_clock)
    QueueControlLocked(c, "CLOCKGEN " + std::to_string(clock_.gen()));
}

void cServer::HandleKey(const std::string &arg)
{
  // "KEY <remote> <key> [Repeat] [Release]" or "KEY <vdr key name>"
  std::istringstream in(arg);
  std::string first, key, flag;
  in >> first;
  if (!(in >> key)) {
    eKeys k = cKey::FromString(first.c_str());
    if (k != kNone)
      cRemote::Put(k);
    return;
  }
  bool repeat = false, release = false;
  while (in >> flag) {
    repeat = repeat || flag == "Repeat";
    release = release || flag == "Release";
  }
  cNetRemote *remote = nullptr;
  for (cRemote *r = Remotes.First(); r; r = Remotes.Next(r))
    if (!strcmp(r->Name(), first.c_str()))
      remote = static_cast<cNetRemote *>(r);  // only Put() of cRemote is used
  if (!remote) {
    if (remotes_ >= kMaxRemotes) {
      if (remotes_ == kMaxRemotes) {
        remotes_++;  // logged once
        esyslog("mpvfe: more than %d remote names, keys of others ignored", kMaxRemotes);
      }
      return;
    }
    remotes_++;
    remote = new cNetRemote(first.c_str());  // in VDR's Remotes, which deletes it
  }
  if (!remote->PutCode(key.c_str(), repeat, release)) {
    if (first == "KBD") {
      uint64_t v = strtoull(key.c_str(), nullptr, 16);
      if (v)
        cRemote::Put(KBDKEY(v));
    } else if (key.size() == 1) {
      cRemote::Put(KBDKEY(key[0]));
    }
  }
}

void cServer::CloseClientLocked(int id, const char *why)
{
  auto &c = clients_[id];
  if (!c)
    return;
  isyslog("mpvfe: client %d: %s", id, why);
  if (c->ctrl >= 0)
    close(c->ctrl);
  if (c->data >= 0)
    close(c->data);
  c.reset();
  UpdatePrimaryLocked();
  cv_.notify_all();
}

void cServer::HandleDiscovery()
{
  char buf[1024];
  sockaddr_in from{};
  socklen_t len = sizeof(from);
  ssize_t r = recvfrom(discovery_fd_, buf, sizeof(buf) - 1, 0, (sockaddr *)&from, &len);
  if (r <= 0)
    return;
  buf[r] = 0;
  if (strncmp(buf, kDiscoveryHead, strlen(kDiscoveryHead)) != 0 || !strstr(buf, "Client:"))
    return;
  {
    std::lock_guard<std::mutex> lk(mtx_);
    size_t n = std::count_if(clients_.begin(), clients_.end(), [](auto &c) { return bool(c); });
    if (n >= clients_.size())
      return;
  }
  std::string msg = std::string(kDiscoveryHead) + "Server port: " + std::to_string(cfg_.port) +
                    "\r\n" + "Server version: " + kProtocolName + "\r\n\r\n";
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(37890);
  to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
  if (sendto(discovery_fd_, msg.data(), msg.size(), 0, (sockaddr *)&to, sizeof(to)) < 0)
    dsyslog("mpvfe: discovery answer: %m");
}

} // namespace mpvfe
