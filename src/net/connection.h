// SPDX-License-Identifier: GPL-2.0-or-later
//
// Connection to a vdr-plugin-xineliboutput server: a text/OSD control
// channel and a TCP data channel, each served by a reader thread that
// feeds a Session.
#pragma once

#include "session.h"
#include "socket.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace vdrfe {

class Connection {
public:
  using LogFn = std::function<void(int level, const std::string &msg)>;

  Connection(Session &session, LogFn log);
  ~Connection();

  // Connect control + data channels. Blocking (a few seconds at most).
  bool open(const std::string &host, int port, std::string &error);

  // Ask for the server's extensions (EXT in the greeting, mpvfe plugin;
  // docs/server-plugin.md). Default on.
  void set_extensions(bool on) { want_ext_ = on; }

  // Reset the session, request the configuration and start reading.
  void start();

  // Send a control line (CRLF is appended). Thread-safe.
  // `quiet`: not traced (lines sent hundreds of times a second)
  bool send_line(const std::string &line, bool quiet = false);

  // Close sockets and join the reader threads.
  void close();

  // False once either channel failed or was closed by the server.
  bool alive() const { return alive_; }
  const std::string &last_error() const { return error_; }
  const std::string &greeting() const { return greeting_; }
  int client_id() const { return client_id_; }

private:
  void control_loop();
  void data_loop();
  void fail(const std::string &why);
  void log(int level, const std::string &m) const { if (log_) log_(level, m); }

  Session &session_;
  LogFn log_;
  net::TcpSocket ctrl_, data_;
  std::mutex send_mutex_;
  std::thread ctrl_thread_, data_thread_;
  std::atomic<bool> alive_{false};
  std::atomic<bool> closing_{false};
  std::string error_;
  std::mutex error_mutex_;
  std::string greeting_;
  bool want_ext_ = true;
  int client_id_ = -1;
};

} // namespace vdrfe
