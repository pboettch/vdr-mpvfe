// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal portable TCP/UDP socket wrapper (POSIX and Winsock).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace vdrfe::net {

#ifdef _WIN32
using native_socket = uintptr_t;
#else
using native_socket = int;
#endif

// Initialize the socket library (Winsock). Safe to call more than once.
bool init();

class TcpSocket {
public:
  TcpSocket() = default;
  ~TcpSocket();
  TcpSocket(const TcpSocket &) = delete;
  TcpSocket &operator=(const TcpSocket &) = delete;
  TcpSocket(TcpSocket &&o) noexcept;
  TcpSocket &operator=(TcpSocket &&o) noexcept;

  bool connect(const std::string &host, int port, int timeout_ms, std::string &error);
  bool valid() const;

  // Blocking I/O. send_all() returns false on error; recv() returns bytes
  // read, 0 on orderly shutdown, < 0 on error.
  bool    send_all(const void *data, size_t len);
  long    recv(void *buf, size_t len);
  // recv() with a timeout; returns -2 on timeout.
  long    recv_timeout(void *buf, size_t len, int timeout_ms);
  // Read one CRLF terminated line (without CRLF), byte by byte.
  bool    read_line(std::string &line, int timeout_ms, size_t max = 4096);

  void set_nodelay(bool on);
  void set_recv_buffer(int bytes);
  // Notice a peer that vanished without closing the connection (power cut,
  // cable pulled): recv() fails then, within kDeadPeerSecs.
  static constexpr int kDeadPeerSecs = 22;
  void detect_dead_peer();

  // IPv4 address/port of the local end (host byte order address).
  bool local_ipv4(uint32_t &addr, uint16_t &port) const;

  void shutdown();
  void close();

private:
  native_socket fd_ = native_socket(~0);
};

// Discover xineliboutput servers via UDP broadcast (port 37890).
struct DiscoveredServer {
  std::string address;
  int port = 0;
  std::string version;
};
bool discover_server(DiscoveredServer &out, int timeout_ms, std::string &error);

} // namespace vdrfe::net
