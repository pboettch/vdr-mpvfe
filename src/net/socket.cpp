// SPDX-License-Identifier: GPL-2.0-or-later
#include "socket.h"

#include <cerrno>
#include <cstring>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
using socklen_t = int;
#  define CLOSESOCK closesocket
#  define SOCK_ERRNO WSAGetLastError()
#  define SHUT_RDWR SD_BOTH
#else
#  include <arpa/inet.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#  define CLOSESOCK ::close
#  define SOCK_ERRNO errno
// macOS: older SDKs lack MSG_NOSIGNAL; SO_NOSIGPIPE on the socket (set in
// connect) keeps a write to a closed connection from raising SIGPIPE there.
#  ifndef MSG_NOSIGNAL
#    define MSG_NOSIGNAL 0
#  endif
#endif

namespace vdrfe::net {

namespace {

constexpr native_socket kInvalid = native_socket(~0);

bool wait_fd(native_socket fd, bool write, int timeout_ms)
{
#ifdef _WIN32
  fd_set set;
  FD_ZERO(&set);
  FD_SET(fd, &set);
  timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
  int r = ::select(0, write ? nullptr : &set, write ? &set : nullptr, nullptr,
                   timeout_ms < 0 ? nullptr : &tv);
  return r > 0;
#else
  pollfd p{fd, short(write ? POLLOUT : POLLIN), 0};
  int r;
  do {
    r = ::poll(&p, 1, timeout_ms);
  } while (r < 0 && errno == EINTR);
  return r > 0;
#endif
}

void set_blocking(native_socket fd, bool blocking)
{
#ifdef _WIN32
  u_long nb = blocking ? 0 : 1;
  ioctlsocket(fd, FIONBIO, &nb);
#else
  int fl = fcntl(fd, F_GETFL);
  fcntl(fd, F_SETFL, blocking ? (fl & ~O_NONBLOCK) : (fl | O_NONBLOCK));
#endif
}

} // namespace

bool init()
{
#ifdef _WIN32
  static bool done = false;
  if (!done) {
    WSADATA d;
    if (WSAStartup(MAKEWORD(2, 2), &d) != 0)
      return false;
    done = true;
  }
#endif
  return true;
}

TcpSocket::~TcpSocket() { close(); }

TcpSocket::TcpSocket(TcpSocket &&o) noexcept : fd_(o.fd_) { o.fd_ = kInvalid; }

TcpSocket &TcpSocket::operator=(TcpSocket &&o) noexcept
{
  if (this != &o) {
    close();
    fd_   = o.fd_;
    o.fd_ = kInvalid;
  }
  return *this;
}

bool TcpSocket::valid() const { return fd_ != kInvalid; }

bool TcpSocket::connect(const std::string &host, int port, int timeout_ms, std::string &error)
{
  close();
  addrinfo hints{};
  hints.ai_family   = AF_INET;  // the xineliboutput protocol is IPv4 only
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *res = nullptr;
  int rc = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
  if (rc != 0 || !res) {
    error = "cannot resolve " + host + ": " + gai_strerror(rc);
    return false;
  }
  for (addrinfo *ai = res; ai; ai = ai->ai_next) {
    native_socket fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd == kInvalid)
      continue;
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    set_blocking(fd, false);
    int r = ::connect(fd, ai->ai_addr, socklen_t(ai->ai_addrlen));
    bool ok = r == 0;
    if (!ok) {
#ifdef _WIN32
      bool pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
      bool pending = errno == EINPROGRESS;
#endif
      if (pending && wait_fd(fd, true, timeout_ms)) {
        int err = 0;
        socklen_t len = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&err), &len);
        ok = err == 0;
        if (!ok)
          error = std::string("connect: ") + std::strerror(err);
      } else {
        error = pending ? "connect: timeout" : std::string("connect: ") + std::strerror(SOCK_ERRNO);
      }
    }
    if (ok) {
      set_blocking(fd, true);
      fd_ = fd;
      break;
    }
    CLOSESOCK(fd);
  }
  freeaddrinfo(res);
  if (fd_ == kInvalid && error.empty())
    error = "connect failed";
  return fd_ != kInvalid;
}

bool TcpSocket::send_all(const void *data, size_t len)
{
  const char *p = static_cast<const char *>(data);
  while (len > 0) {
#ifdef _WIN32
    int n = ::send(fd_, p, int(len), 0);
#else
    ssize_t n = ::send(fd_, p, len, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
#endif
    if (n <= 0)
      return false;
    p += n;
    len -= size_t(n);
  }
  return true;
}

long TcpSocket::recv(void *buf, size_t len)
{
  for (;;) {
#ifdef _WIN32
    int n = ::recv(fd_, static_cast<char *>(buf), int(len), 0);
#else
    ssize_t n = ::recv(fd_, buf, len, 0);
    if (n < 0 && errno == EINTR)
      continue;
#endif
    return long(n);
  }
}

long TcpSocket::recv_timeout(void *buf, size_t len, int timeout_ms)
{
  if (!wait_fd(fd_, false, timeout_ms))
    return -2;
  return recv(buf, len);
}

bool TcpSocket::read_line(std::string &line, int timeout_ms, size_t max)
{
  line.clear();
  for (;;) {
    char c;
    long n = recv_timeout(&c, 1, timeout_ms);
    if (n <= 0)
      return false;
    if (c == '\n') {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      return true;
    }
    line += c;
    if (line.size() > max)
      return false;
  }
}

void TcpSocket::set_nodelay(bool on)
{
  int v = on;
  setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&v), sizeof(v));
}

void TcpSocket::set_recv_buffer(int bytes)
{
  setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&bytes), sizeof(bytes));
}

void TcpSocket::detect_dead_peer()
{
  auto set = [this](int level, int name, int v) {
    setsockopt(fd_, level, name, reinterpret_cast<const char *>(&v), sizeof(v));
  };
  // Probes after 10 s of silence, 4 of them 3 s apart; the system's defaults
  // are 2 h and then 11 min. There are none while something sent is not
  // acknowledged (CLOCK lines: repeated for about 15 min), but on the data
  // connection the client sends nothing.
  constexpr int kIdle = 10, kInterval = 3, kProbes = 4;
  static_assert(kIdle + kInterval * kProbes == kDeadPeerSecs, "see socket.h");
  set(SOL_SOCKET, SO_KEEPALIVE, 1);
#if defined(TCP_KEEPIDLE)
  set(IPPROTO_TCP, TCP_KEEPIDLE, kIdle);
#elif defined(TCP_KEEPALIVE)  // macOS
  set(IPPROTO_TCP, TCP_KEEPALIVE, kIdle);
#endif
#ifdef TCP_KEEPINTVL
  set(IPPROTO_TCP, TCP_KEEPINTVL, kInterval);
#endif
#ifdef TCP_KEEPCNT
  set(IPPROTO_TCP, TCP_KEEPCNT, kProbes);
#endif
}

bool TcpSocket::local_ipv4(uint32_t &addr, uint16_t &port) const
{
  sockaddr_in sin{};
  socklen_t len = sizeof(sin);
  if (getsockname(fd_, reinterpret_cast<sockaddr *>(&sin), &len) != 0 || sin.sin_family != AF_INET)
    return false;
  addr = ntohl(sin.sin_addr.s_addr);
  port = ntohs(sin.sin_port);
  return true;
}

void TcpSocket::shutdown()
{
  if (fd_ != kInvalid)
    ::shutdown(fd_, SHUT_RDWR);
}

void TcpSocket::close()
{
  if (fd_ != kInvalid) {
    CLOSESOCK(fd_);
    fd_ = kInvalid;
  }
}

} // namespace vdrfe::net
