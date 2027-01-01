// SPDX-License-Identifier: GPL-2.0-or-later
//
// vdr-mpvfe: remote frontend for vdr-plugin-xineliboutput based on libmpv.
#include "connection.h"
#ifdef __APPLE__
#  include "macos_app.h"
#endif
#include "mpv_player.h"
#include "options.h"
#include "session.h"
#include "socket.h"

#include <atomic>
#include <chrono>
#include <clocale>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <thread>

#ifdef __GLIBC__
#  include <malloc.h>
#endif

using namespace vdrfe;

namespace {

std::mutex g_log_mutex;
int g_verbose = 0;

void log_msg(int level, const std::string &msg)
{
  if (level > g_verbose + 1)
    return;
  std::lock_guard<std::mutex> lk(g_log_mutex);
  auto now = std::chrono::system_clock::now();
  auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  std::time_t t = std::time_t(ms / 1000);
  char ts[16];
  std::strftime(ts, sizeof(ts), "%H:%M:%S", std::localtime(&t));
  static const char *tag[] = {"error", "info", "debug", "trace"};
  std::fprintf(stderr, "%s.%03d [%s] %s\n", ts, int(ms % 1000), tag[std::min(level, 3)],
               msg.c_str());
}

// Everything after the options: connect, play, reconnect until the player quits.
int run_client(Options &opts)
{
  net::init();

  if (opts.host.empty()) {
    log_msg(1, "searching for a VDR server ...");
    net::DiscoveredServer s;
    std::string err;
    if (!net::discover_server(s, 3000, err)) {
      log_msg(0, err + " (give the server address on the command line)");
      return 1;
    }
    log_msg(1, "found server " + s.address + ":" + std::to_string(s.port) +
                   (s.version.empty() ? "" : " (" + s.version + ")"));
    opts.host = s.address;
    opts.port = s.port;
  }

  MpvPlayer player(opts);
  player.on_log = log_msg;
  std::string err;
  if (!player.init(err)) {
    log_msg(0, err);
    return 1;
  }

  Connection *conn_ptr = nullptr;
  Session session(
      player, [&](const std::string &line) { if (conn_ptr) conn_ptr->send_line(line); },
      log_msg);
  Connection conn(session, log_msg);
  conn_ptr = &conn;
  conn.set_extensions(opts.server_ext);
  player.set_session(&session);
  session.set_passthrough(opts.passthrough);
  // Keys and unasked STC lines share one order: after a key no line
  // computed before it may follow it (Session::key_sent).
  std::mutex send_order;
  player.on_key = [&](const std::string &key) {
    std::lock_guard<std::mutex> lk(send_order);
    session.key_sent();
    conn.send_line("KEY " + key);
  };

  // Connection supervisor: connect, watch, reconnect.
  std::atomic<bool> stop{false};
  std::atomic<int> exit_code{0};  // 1: connection failed with --no-reconnect
  std::mutex stop_mutex;
  std::condition_variable stop_cv;
  auto wait = [&](int ms) {
    std::unique_lock<std::mutex> lk(stop_mutex);
    stop_cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return stop.load(); });
  };
  std::thread supervisor([&] {
    bool ever_connected = false;
    while (!stop) {
      std::string target = opts.host + ":" + std::to_string(opts.port);
      player.show_message("Connecting to " + target + " ...", 10000);
      std::string error;
      if (!conn.open(opts.host, opts.port, error)) {
        log_msg(0, "cannot connect to " + target + ": " + error);
        player.show_message("Cannot connect to " + target + "\n" + error, 4000);
        conn.close();
        if (!opts.reconnect && !ever_connected) {
          exit_code = 1;
          player.quit();
          return;
        }
        wait(3000);
        continue;
      }
      ever_connected = true;
      player.show_message("", 1);
      conn.start();
      while (!stop && conn.alive()) {
        wait(200);
        session.tick();
      }
      if (stop)
        break;
      std::string why = conn.last_error();
      // unblock the data thread if it waits for buffer space
      player.restart_stream({});
      conn.close();
      if (!opts.reconnect) {
        log_msg(0, "connection lost: " + why);
        exit_code = 1;
        player.quit();
        return;
      }
      player.show_message("Connection lost (" + why + "), reconnecting ...", 4000);
      wait(1000);
    }
    conn.close();
  });

  // Answers GETSTC ahead of time while the server polls (Session::stc_push_line)
  std::mutex push_mutex;
  std::condition_variable push_cv;
  bool push_wake = false;
  session.on_stc_poll = [&] {
    {
      std::lock_guard<std::mutex> lk(push_mutex);
      push_wake = true;
    }
    push_cv.notify_one();
  };
  std::thread pusher([&] {
    std::unique_lock<std::mutex> lk(push_mutex);
    while (!stop) {
      push_cv.wait(lk, [&] { return push_wake || stop.load(); });
      push_wake = false;
      while (!stop) {
        lk.unlock();
        bool sent = false;
        {
          std::lock_guard<std::mutex> order(send_order);
          std::string line = session.stc_push_line();
          if (!line.empty() && conn.alive())
            conn.send_line(line, true);
          sent = !line.empty();
        }
        lk.lock();
        if (!sent && !session.answer_held())
          break;
        push_cv.wait_for(lk, std::chrono::milliseconds(Session::kStcPushMs),
                         [&] { return stop.load(); });
      }
    }
  });

  // Position reports for a server with the CLOCK extension (mpvfe plugin)
  std::thread reporter([&] {
    while (!stop) {
      wait(Session::kClockPollMs);
      if (stop || !conn.alive())
        continue;
      std::lock_guard<std::mutex> order(send_order);
      std::string line = session.clock_line();
      if (!line.empty())
        conn.send_line(line);
    }
  });

  player.run();

  stop = true;
  stop_cv.notify_all();
  {
    std::lock_guard<std::mutex> lk(push_mutex);
    push_cv.notify_all();
  }
  pusher.join();
  reporter.join();
  player.buffer().close();  // unblocks a data thread waiting for buffer space
  supervisor.join();
  auto st = session.stats();
  log_msg(2, "stats: frames " + std::to_string(st.frames) + ", bytes " + std::to_string(st.bytes) +
                 ", dropped " + std::to_string(st.dropped) + ", discards " +
                 std::to_string(st.discards) + ", osd " + std::to_string(st.osd_cmds) +
                 ", GETSTC " + std::to_string(st.stc_polls) + ", STC pushed " +
                 std::to_string(st.stc_pushes) + ", held " + std::to_string(st.stc_held));
  return exit_code;
}

} // namespace

int main(int argc, char **argv)
{
#ifdef __GLIBC__
  // glibc gives each thread that allocates its own arena (up to 8 per
  // core), and mpv starts new decoder and demuxer threads for every stream:
  // with many channel switches and replays the memory freed in one arena
  // is not reused by the next stream's threads, and the client grew by
  // about 10 MB per 100 s of zapping and trick play (container soak). Two
  // arenas kept it flat. MALLOC_ARENA_MAX in the environment wins.
  if (!std::getenv("MALLOC_ARENA_MAX"))
    mallopt(M_ARENA_MAX, 2);
#endif
  // libmpv requires the C numeric locale
  std::setlocale(LC_NUMERIC, "C");

  Options opts;
  if (int rc = parse_options(argc, argv, opts))
    return rc == 1 ? 0 : rc;
  g_verbose = opts.verbose;

#ifndef _WIN32
  // Wayland does not let a window choose its position: when one is asked
  // for, mpv opens the window through X11 (Xwayland), which the compositor
  // places as asked. Without WAYLAND_DISPLAY mpv skips its Wayland outputs
  // and keeps its usual choice otherwise (forcing gpu-context=x11egl broke
  // -o gpu-api=vulkan). Done before any thread starts.
  if (use_xwayland(opts, std::getenv("WAYLAND_DISPLAY"), std::getenv("DISPLAY"))) {
    unsetenv("WAYLAND_DISPLAY");
    log_msg(1, "window position given: using X11 (Xwayland), Wayland windows cannot be placed");
  }
#endif

#ifdef __APPLE__
  // mpv drives its window from the main thread and the Cocoa event loop
  // there; without a window (--vo=null) there is nothing to drive.
  if (opens_window(opts))
    return run_with_cocoa_loop([&] { return run_client(opts); });
#endif
  return run_client(opts);
}
