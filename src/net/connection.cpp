// SPDX-License-Identifier: GPL-2.0-or-later
#include "connection.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace vdrfe {

Connection::Connection(Session &session, LogFn log) : session_(session), log_(std::move(log))
{
  net::init();
}

Connection::~Connection() { close(); }

bool Connection::open(const std::string &host, int port, std::string &error)
{
  close();
  closing_ = false;

  // --- control channel
  if (!ctrl_.connect(host, port, 3000, error))
    return false;
  ctrl_.set_recv_buffer(128 * 1024);
  ctrl_.detect_dead_peer();
  if (!ctrl_.send_all("CONTROL\r\n", 9)) {
    error = "control channel write failed";
    return false;
  }
  if (!ctrl_.read_line(greeting_, 4000)) {
    error = "server not replying";
    return false;
  }
  if (greeting_.rfind("Access denied", 0) == 0) {
    error = "access denied by server (add this host to "
            "plugins/xineliboutput/allowed_hosts.conf on the VDR server)";
    return false;
  }
  if (greeting_.rfind("Server busy", 0) == 0) {
    error = "server busy (too many clients)";
    return false;
  }
  if (greeting_.find("VDR-") == std::string::npos ||
      greeting_.find("xineliboutput-") == std::string::npos ||
      greeting_.find("READY") == std::string::npos) {
    error = "unrecognized server greeting: " + greeting_;
    return false;
  }
  std::string line;
  if (ctrl_.read_line(line, 4000) && line.rfind("CLIENT-ID ", 0) == 0)
    client_id_ = std::atoi(line.c_str() + 10);
  else
    client_id_ = -1;
  ctrl_.set_nodelay(true);
  log(1, "connected: " + greeting_ + " (client id " + std::to_string(client_id_) + ")");
  // The mpvfe plugin offers extensions; xineliboutput does not ("EXT" is
  // the last word of the greeting). The answer comes on the control loop.
  if (want_ext_ && (greeting_.size() >= 4 && greeting_.compare(greeting_.size() - 4, 4, " EXT") == 0)) {
    static const char req[] = "EXT CLOCK PACE\r\n";
    log(3, "-> EXT CLOCK PACE");
    if (!ctrl_.send_all(req, sizeof(req) - 1)) {
      error = "control channel write failed";
      return false;
    }
  }

  // --- data channel (TCP)
  uint32_t ip = 0;
  uint16_t cport = 0;
  ctrl_.local_ipv4(ip, cport);
  if (!data_.connect(host, port, 3000, error))
    return false;
  data_.set_recv_buffer(512 * 1024);
  data_.detect_dead_peer();
  char req[128];
  std::snprintf(req, sizeof(req), "DATA %d 0x%x:%u %u.%u.%u.%u\r\n", client_id_, ip,
                unsigned(cport), (ip >> 24) & 0xff, (ip >> 16) & 0xff, (ip >> 8) & 0xff,
                ip & 0xff);
  if (!data_.send_all(req, std::strlen(req))) {
    error = "data channel write failed";
    return false;
  }
  char ack[6];
  size_t got = 0;
  while (got < sizeof(ack)) {
    long n = data_.recv_timeout(ack + got, sizeof(ack) - got, 4000);
    if (n <= 0) {
      error = "data channel: no reply from server";
      return false;
    }
    got += size_t(n);
  }
  if (std::string(ack, 6) != "DATA\r\n") {
    std::string rest;
    data_.read_line(rest, 500);
    error = "server refused TCP data channel: " + std::string(ack, 6) + rest;
    return false;
  }
  alive_ = true;
  return true;
}

void Connection::start()
{
  session_.reset();
  // ARGB OSD with RLE compression; the server then can offer true color
  // OSDs (high color skins) to VDR.
  send_line("INFO ARGBOSD RLE");
  session_.config_sent();  // the first reply times the round trip
  send_line("CONFIG");
  ctrl_thread_ = std::thread([this] { control_loop(); });
  data_thread_ = std::thread([this] { data_loop(); });
}

bool Connection::send_line(const std::string &line, bool quiet)
{
  std::lock_guard<std::mutex> lk(send_mutex_);
  if (!ctrl_.valid())
    return false;
  if (!quiet)
    log(3, "-> " + line);
  std::string s = line + "\r\n";
  if (!ctrl_.send_all(s.data(), s.size())) {
    fail("control channel write failed");
    return false;
  }
  return true;
}

void Connection::fail(const std::string &why)
{
  {
    std::lock_guard<std::mutex> lk(error_mutex_);
    if (error_.empty() && !closing_)
      error_ = why;
  }
  if (alive_.exchange(false) && !closing_)
    log(1, "connection lost: " + why);
  ctrl_.shutdown();
  data_.shutdown();
}

void Connection::control_loop()
{
  ControlStreamParser parser;
  parser.on_line = [this](const std::string &l) { session_.handle_line(l); };
  parser.on_osd  = [this](OsdCommand &&c) { session_.handle_osd(std::move(c)); };
  std::vector<uint8_t> buf(64 * 1024);
  while (alive_) {
    long n = ctrl_.recv(buf.data(), buf.size());
    if (n <= 0) {
      fail(n == 0 ? "server closed control connection" : "control channel read error");
      break;
    }
    if (!parser.feed(buf.data(), size_t(n))) {
      fail("control protocol error: " + parser.error());
      break;
    }
  }
}

void Connection::data_loop()
{
  DataStreamParser parser;
  parser.on_frame = [this](DataFrame &&f) { session_.handle_frame(std::move(f)); };
  std::vector<uint8_t> buf(256 * 1024);
  while (alive_) {
    long n = data_.recv(buf.data(), buf.size());
    if (n <= 0) {
      fail(n == 0 ? "server closed data connection" : "data channel read error");
      break;
    }
    if (!parser.feed(buf.data(), size_t(n))) {
      fail("data protocol error: " + parser.error());
      break;
    }
  }
}

void Connection::close()
{
  closing_ = true;
  if (ctrl_.valid() && alive_) {
    std::lock_guard<std::mutex> lk(send_mutex_);
    ctrl_.send_all("CLOSE\r\n", 7);
  }
  alive_ = false;
  ctrl_.shutdown();
  data_.shutdown();
  if (ctrl_thread_.joinable())
    ctrl_thread_.join();
  if (data_thread_.joinable())
    data_thread_.join();
  {
    std::lock_guard<std::mutex> lk(send_mutex_);
    ctrl_.close();
  }
  data_.close();
  std::lock_guard<std::mutex> lk(error_mutex_);
  error_.clear();
}

} // namespace vdrfe
