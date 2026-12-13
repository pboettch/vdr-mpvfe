// SPDX-License-Identifier: GPL-2.0-or-later
#include "options.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef VDRFE_VERSION
#  define VDRFE_VERSION "dev"
#endif

namespace vdrfe {

namespace {

void usage(const char *prog)
{
  std::printf(
    "vdr-mpvfe " VDRFE_VERSION " - remote frontend for vdr-plugin-xineliboutput\n"
    "\n"
    "Usage: %s [options] [host[:port] | xvdr://host[:port]]\n"
    "\n"
    "Without a host the server is searched on the local network.\n"
    "\n"
    "Options:\n"
    "  -f, --fullscreen          start in fullscreen mode\n"
    "  -g, --geometry=WxH[+X+Y]  initial window geometry (mpv syntax)\n"
    "      --hwdec=MODE          mpv hardware decoding mode (default auto-safe)\n"
    "      --vo=DRIVER           mpv video output (default: mpv's choice)\n"
    "      --ao=DRIVER           mpv audio output\n"
    "  -k, --keys=MODE           xkeysym: send keys like vdr-sxfe (\"XKeySym Up\",\n"
    "                            mapped by VDR's remote.conf; default)\n"
    "                            vdr: send VDR key names directly (\"Menu\", \"Ok\")\n"
    "      --no-hotkeys          send F11 and other local hotkeys to VDR as well\n"
    "      --no-reconnect        exit when the connection is lost\n"
    "      --title=TEXT          window title (default VDR)\n"
    "      --use-mpv-config      load the user's mpv.conf\n"
    "  -o, --mpv-option=K=V      pass an option to mpv (repeatable)\n"
    "  -v, --verbose             more log output (repeat for protocol traces)\n"
    "  -h, --help                show this help\n"
    "  -V, --version             show version\n"
    "\n"
    "Local hotkeys: F11 or double click toggles fullscreen, Ctrl+Q quits.\n",
    prog);
}

bool take_value(const char *arg, const char *longname, const char *shortname, int &i, int argc,
                char **argv, std::string &val)
{
  size_t ln = std::strlen(longname);
  if (std::strncmp(arg, longname, ln) == 0) {
    if (arg[ln] == '=') {
      val = arg + ln + 1;
      return true;
    }
    if (arg[ln] == 0 && i + 1 < argc) {
      val = argv[++i];
      return true;
    }
  }
  if (shortname && std::strcmp(arg, shortname) == 0 && i + 1 < argc) {
    val = argv[++i];
    return true;
  }
  return false;
}

bool parse_target(std::string t, Options &o)
{
  for (const char *scheme : {"xvdr+tcp://", "xvdr://", "xvdr+auto://"}) {
    size_t n = std::strlen(scheme);
    if (t.compare(0, n, scheme) == 0) {
      t = t.substr(n);
      break;
    }
  }
  while (!t.empty() && t.back() == '/')
    t.pop_back();
  if (t.empty())
    return true;  // discovery
  size_t c = t.rfind(':');
  if (c != std::string::npos) {
    int p = std::atoi(t.c_str() + c + 1);
    if (p <= 0 || p > 65535)
      return false;
    o.port = p;
    t = t.substr(0, c);
  }
  o.host = t;
  return true;
}

} // namespace

int parse_options(int argc, char **argv, Options &o)
{
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    std::string v;
    if (!std::strcmp(a, "-h") || !std::strcmp(a, "--help")) {
      usage(argv[0]);
      return 1;
    } else if (!std::strcmp(a, "-V") || !std::strcmp(a, "--version")) {
      std::printf("vdr-mpvfe " VDRFE_VERSION "\n");
      return 1;
    } else if (!std::strcmp(a, "-f") || !std::strcmp(a, "--fullscreen")) {
      o.fullscreen = true;
    } else if (!std::strcmp(a, "-v") || !std::strcmp(a, "--verbose")) {
      o.verbose++;
    } else if (!std::strcmp(a, "-vv")) {
      o.verbose += 2;
    } else if (!std::strcmp(a, "--no-hotkeys")) {
      o.hotkeys = false;
    } else if (!std::strcmp(a, "--no-reconnect")) {
      o.reconnect = false;
    } else if (!std::strcmp(a, "--use-mpv-config")) {
      o.use_mpv_config = true;
    } else if (take_value(a, "--geometry", "-g", i, argc, argv, v)) {
      o.geometry = v;
    } else if (take_value(a, "--hwdec", nullptr, i, argc, argv, v)) {
      o.hwdec = v;
    } else if (take_value(a, "--vo", nullptr, i, argc, argv, v)) {
      o.vo = v;
    } else if (take_value(a, "--ao", nullptr, i, argc, argv, v)) {
      o.ao = v;
    } else if (take_value(a, "--title", nullptr, i, argc, argv, v)) {
      o.title = v;
    } else if (take_value(a, "--keys", "-k", i, argc, argv, v)) {
      if (v == "xkeysym")
        o.keymode = KeyMode::XKeySym;
      else if (v == "vdr")
        o.keymode = KeyMode::Direct;
      else {
        std::fprintf(stderr, "invalid --keys mode '%s' (xkeysym or vdr)\n", v.c_str());
        return 2;
      }
    } else if (take_value(a, "--mpv-option", "-o", i, argc, argv, v)) {
      size_t eq = v.find('=');
      if (eq == std::string::npos || eq == 0) {
        std::fprintf(stderr, "--mpv-option expects KEY=VALUE\n");
        return 2;
      }
      o.mpv_options.emplace_back(v.substr(0, eq), v.substr(eq + 1));
    } else if (take_value(a, "--osd-dump", nullptr, i, argc, argv, v)) {
      o.osd_dump = v;
    } else if (take_value(a, "--script-keys", nullptr, i, argc, argv, v)) {
      o.script_keys = v;
    } else if (take_value(a, "--stream-dump", nullptr, i, argc, argv, v)) {
      o.stream_dump = v;
    } else if (take_value(a, "--screenshot", nullptr, i, argc, argv, v)) {
      // SECONDS:FILE
      size_t c = v.find(':');
      if (c == std::string::npos) {
        std::fprintf(stderr, "--screenshot expects SECONDS:FILE\n");
        return 2;
      }
      o.screenshot_at = std::atof(v.substr(0, c).c_str());
      o.screenshot    = v.substr(c + 1);
    } else if (take_value(a, "--exit-after", nullptr, i, argc, argv, v)) {
      o.exit_after = std::atof(v.c_str());
    } else if (a[0] == '-' && a[1]) {
      std::fprintf(stderr, "unknown option %s (see --help)\n", a);
      return 2;
    } else if (!parse_target(a, o)) {
      std::fprintf(stderr, "invalid server address '%s'\n", a);
      return 2;
    }
  }
  return 0;
}

} // namespace vdrfe
