// SPDX-License-Identifier: GPL-2.0-or-later
//
// xineliboutput server discovery: the client broadcasts
//   "VDR xineliboutput DISCOVERY 1.0\r\nClient: <ip>:<port>\r\n\r\n"
// to UDP port 37890 and servers answer with a broadcast
//   "VDR xineliboutput DISCOVERY 1.0\r\nServer port: <port>\r\n"
//   ["Server address: <ip>\r\n"] ["Server version: ...\r\n"] "\r\n"
#include "socket.h"

#include <chrono>
#include <cstring>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
using socklen_t = int;
#  define CLOSESOCK closesocket
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#  define CLOSESOCK ::close
#endif

namespace vdrfe::net {

namespace {

constexpr int kDiscoveryPort = 37890;
const char kHdr[]    = "VDR xineliboutput DISCOVERY 1.0\r\n";
const char kSvrTag[] = "Server port: ";

std::string field(const std::string &msg, const char *tag)
{
  size_t p = msg.find(tag);
  if (p == std::string::npos)
    return {};
  p += std::strlen(tag);
  size_t e = msg.find("\r\n", p);
  return msg.substr(p, e == std::string::npos ? std::string::npos : e - p);
}

} // namespace

bool discover_server(DiscoveredServer &out, int timeout_ms, std::string &error)
{
  init();
  native_socket fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd == native_socket(~0)) {
    error = "discovery: socket() failed";
    return false;
  }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
#ifdef SO_REUSEPORT
  setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char *>(&one), sizeof(one));
#endif
  setsockopt(fd, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&one), sizeof(one));

  sockaddr_in local{};
  local.sin_family      = AF_INET;
  local.sin_port        = htons(kDiscoveryPort);
  local.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, reinterpret_cast<sockaddr *>(&local), sizeof(local)) != 0) {
    error = "discovery: cannot bind UDP port 37890 (is a VDR server running locally?)";
    CLOSESOCK(fd);
    return false;
  }

  std::string query = std::string(kHdr) + "Client: 0.0.0.0:" +
                      std::to_string(kDiscoveryPort) + "\r\n\r\n";
  sockaddr_in bc{};
  bc.sin_family      = AF_INET;
  bc.sin_port        = htons(kDiscoveryPort);
  bc.sin_addr.s_addr = htonl(INADDR_BROADCAST);

  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  auto next_send = std::chrono::steady_clock::now();
  bool found = false;
  while (!found) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      break;
    if (now >= next_send) {
      sendto(fd, query.data(), int(query.size()), 0, reinterpret_cast<sockaddr *>(&bc),
             sizeof(bc));
      next_send = now + std::chrono::milliseconds(500);
    }
    int wait = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::min(deadline, next_send) - now).count());
#ifdef _WIN32
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    timeval tv{wait / 1000, (wait % 1000) * 1000};
    if (select(0, &set, nullptr, nullptr, &tv) <= 0)
      continue;
#else
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, wait) <= 0)
      continue;
#endif
    char buf[1024];
    sockaddr_in from{};
    socklen_t flen = sizeof(from);
    int n = int(recvfrom(fd, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr *>(&from), &flen));
    if (n <= 0)
      continue;
    buf[n] = 0;
    std::string msg(buf, size_t(n));
    if (msg.compare(0, std::strlen(kHdr), kHdr) != 0 || msg.find(kSvrTag) == std::string::npos)
      continue;  // our own query or something else
    int port = std::atoi(field(msg, kSvrTag).c_str());
    if (port <= 0 || port > 65535)
      continue;
    std::string addr = field(msg, "Server address: ");
    while (!addr.empty() && addr.back() == ' ')
      addr.pop_back();
    if (addr.empty()) {
      char ip[INET_ADDRSTRLEN] = {0};
      inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
      addr = ip;
    }
    out.address = addr;
    out.port    = port;
    out.version = field(msg, "Server version: ");
    found = true;
  }
  CLOSESOCK(fd);
  if (!found)
    error = "no VDR xineliboutput server found on the local network";
  return found;
}

} // namespace vdrfe::net
