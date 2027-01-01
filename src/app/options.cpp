// SPDX-License-Identifier: GPL-2.0-or-later
#include "options.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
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
    "  -g, --geometry=WxH[+X+Y]  window size and position (X style, as mpv's\n"
    "                            --geometry; -X/-Y count from the right/bottom)\n"
    "      --no-border           window without title bar and frame (drag it with\n"
    "                            the mouse)\n"
    "  -w, --width=W             window width\n"
    "  -h, --height=H            window height\n"
    "      --hwdec=MODE          mpv hardware decoding mode (default auto-safe)\n"
    "      --vo=DRIVER           mpv video output (default: mpv's choice; list:\n"
    "                            mpv --vo=help); falls back to mpv's choice\n"
    "      --ao=DRIVER           mpv audio output (list: mpv --ao=help)\n"
    "      --passthrough[=LIST]  send these audio codecs undecoded to the output\n"
    "                            (S/PDIF or HDMI to a receiver): ac3, eac3, dts,\n"
    "                            dts-hd, truehd; alone: ac3. List only what the\n"
    "                            output takes: a refused codec stops playback\n"
    "  -k, --keys=MODE           xkeysym: send keys like vdr-sxfe (\"XKeySym Up\",\n"
    "                            mapped by VDR's remote.conf; default)\n"
    "                            vdr: send VDR key names directly (\"Menu\", \"Ok\")\n"
    "      --no-hotkeys          send F11 and other local hotkeys to VDR as well\n"
    "      --no-reconnect        exit when the connection is lost\n"
    "      --no-server-ext       do not use the extensions of the mpvfe server\n"
    "                            plugin (position reports, paced read-ahead)\n"
    "      --title=TEXT          window title (default VDR)\n"
    "      --use-mpv-config      load the user's mpv.conf\n"
    "  -o, --mpv-option=K=V      pass an option to mpv (repeatable)\n"
    "  -v, --verbose             more log output (-vv: protocol trace, mpv log)\n"
    "  -H, --help                show this help\n"
    "      --version             show version\n"
    "\n"
    "Local hotkeys: F11 or double click toggles fullscreen, Esc or Ctrl+Q\n"
    "quits (with --no-hotkeys they go to VDR).\n"
    "\n"
    "On Wayland a window cannot choose its position: with a position in\n"
    "--geometry the window is opened through X11 (Xwayland) instead. Window\n"
    "managers may keep a window inside the screen (KDE does): to have no\n"
    "title bar, use --no-border rather than a negative offset.\n",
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
  // value attached to the short option, as getopt allows: -g800x450+0+0
  if (shortname && std::strncmp(arg, shortname, 2) == 0 && arg[2]) {
    val = arg + 2;
    return true;
  }
  return false;
}

// -v, -vv, -vvvv ...: number of v's, 0 if not that
int verbose_flags(const char *a)
{
  if (a[0] != '-' || a[1] != 'v')
    return 0;
  int n = 0;
  for (const char *c = a + 1; *c; c++, n++)
    if (*c != 'v')
      return 0;
  return n;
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
    if (!std::strcmp(a, "-H") || !std::strcmp(a, "--help")) {
      usage(argv[0]);
      return 1;
    } else if (!std::strcmp(a, "--version")) {
      std::printf("vdr-mpvfe " VDRFE_VERSION "\n");
      return 1;
    } else if (!std::strcmp(a, "-f") || !std::strcmp(a, "--fullscreen")) {
      o.fullscreen = true;
    } else if (!std::strcmp(a, "--verbose")) {
      o.verbose++;
    } else if (int n = verbose_flags(a)) {
      o.verbose += n;
    } else if (!std::strcmp(a, "--no-border")) {
      o.border = false;
    } else if (!std::strcmp(a, "--no-hotkeys")) {
      o.hotkeys = false;
    } else if (!std::strcmp(a, "--no-reconnect")) {
      o.reconnect = false;
    } else if (!std::strcmp(a, "--no-server-ext")) {
      o.server_ext = false;
    } else if (!std::strcmp(a, "--use-mpv-config")) {
      o.use_mpv_config = true;
    } else if (take_value(a, "--geometry", "-g", i, argc, argv, v)) {
      o.geometry = v;
    } else if (take_value(a, "--width", "-w", i, argc, argv, v) ||
               take_value(a, "--height", "-h", i, argc, argv, v)) {
      bool w = !std::strncmp(a, "--w", 3) || !std::strncmp(a, "-w", 2);
      char *end = nullptr;
      long n = std::strtol(v.c_str(), &end, 10);
      if (v.empty() || *end || n <= 0 || n > 32767) {
        std::fprintf(stderr, "invalid --%s '%s'\n", w ? "width" : "height", v.c_str());
        return 2;
      }
      (w ? o.width : o.height) = int(n);
    } else if (take_value(a, "--hwdec", nullptr, i, argc, argv, v)) {
      o.hwdec = v;
    } else if (take_value(a, "--vo", nullptr, i, argc, argv, v)) {
      o.vo = v;
    } else if (take_value(a, "--ao", nullptr, i, argc, argv, v)) {
      o.ao = v;
    } else if (!std::strcmp(a, "--passthrough")) {
      o.passthrough = "ac3";  // never takes the next argument: it may be the host
    } else if (!std::strncmp(a, "--passthrough=", 14)) {
      o.passthrough = a + 14;
      std::string bad;
      if (!valid_passthrough(o.passthrough, bad)) {
        std::fprintf(stderr, "invalid --passthrough codec '%s' (ac3, eac3, dts, dts-hd, truehd)\n",
                     bad.c_str());
        return 2;
      }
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
  if ((o.width || o.height) && o.geometry.find(':') != std::string::npos) {
    std::fprintf(stderr, "--width/--height need a +X+Y position in --geometry, not X:Y\n");
    return 2;
  }
  return 0;
}

namespace {

// Split an mpv geometry into size ("WxH") and position ("+X+Y", "-X+Y",
// ..., or the whole "X:Y" form).
void split_geometry(const std::string &g, std::string &size, std::string &pos)
{
  size_t p = g.find(':') != std::string::npos ? 0 : g.find_first_of("+-");
  size     = g.substr(0, p);
  pos      = p == std::string::npos ? "" : g.substr(p);
}

} // namespace

bool valid_passthrough(const std::string &codecs, std::string &bad)
{
  static const char *known[] = {"ac3", "eac3", "dts", "dts-hd", "truehd"};
  size_t start = 0;
  for (;;) {
    size_t comma = codecs.find(',', start);
    std::string c = codecs.substr(start, comma == std::string::npos ? comma : comma - start);
    if (std::find(std::begin(known), std::end(known), c) == std::end(known)) {
      bad = c;
      return false;
    }
    if (comma == std::string::npos)
      return true;
    start = comma + 1;
  }
}

std::string window_geometry(const Options &o)
{
  std::string size, pos;
  split_geometry(o.geometry, size, pos);
  if (o.width || o.height) {
    size_t x      = size.find('x');
    std::string w = x == std::string::npos ? size : size.substr(0, x);
    std::string h = x == std::string::npos ? "" : size.substr(x + 1);
    if (o.width)
      w = std::to_string(o.width);
    if (o.height)
      h = std::to_string(o.height);
    size = h.empty() ? w : w + "x" + h;
  }
  return size + pos;
}

bool geometry_has_position(const std::string &geometry)
{
  std::string size, pos;
  split_geometry(geometry, size, pos);
  return !pos.empty();
}

std::vector<std::pair<std::string, std::string>> window_mpv_options(const Options &o)
{
  std::vector<std::pair<std::string, std::string>> r;
  if (o.fullscreen)
    r.emplace_back("fullscreen", "yes");
  if (!o.border)
    r.emplace_back("border", "no");
  std::string g = window_geometry(o), size, pos;
  split_geometry(g, size, pos);
  if (!g.empty())
    r.emplace_back("geometry", g);
  if (size.empty())  // no size asked for, also with a position only
    r.emplace_back("autofit", "1280x720");
  return r;
}

std::string mpv_driver_list(const std::string &name)
{
  if (name.empty() || name.back() == ',')
    return name;
  return name + ",";  // trailing comma: mpv falls back to its own choice
}

std::vector<std::pair<std::string, std::string>> audio_mpv_options(const Options &o)
{
  std::vector<std::pair<std::string, std::string>> r;
  if (o.passthrough.empty()) {
    if (!o.ao.empty())
      r.emplace_back("ao", mpv_driver_list(o.ao));
    return r;
  }
  // No fallback to mpv's own choice: a refused format must end in decoding,
  // not in the next driver (pipewire accepts the format and stalls).
#ifdef _WIN32
  if (!o.ao.empty())
    r.emplace_back("ao", o.ao);
#else
  r.emplace_back("ao", o.ao.empty() ? "pulse,alsa" : o.ao);
#endif
  r.emplace_back("audio-spdif", o.passthrough);
  // Keep the output running with silence while paused: a corked PulseAudio
  // passthrough stream left the HDMI output repeating its last buffer.
  r.emplace_back("audio-stream-silence", "yes");
  return r;
}

bool use_xwayland(const Options &o, bool wayland, bool x11)
{
  if (!wayland || !x11 || !geometry_has_position(window_geometry(o)))
    return false;
  std::string vo = o.vo.substr(0, o.vo.find(','));
  if (vo == "null" || o.vo.find("wayland") != std::string::npos)
    return false;
  for (const auto &kv : o.mpv_options)  // the user chose the output
    if (kv.first == "gpu-context" || kv.first == "vo")
      return false;
  return true;
}

bool opens_window(const Options &o)
{
  std::string vo = o.vo;
  for (const auto &kv : o.mpv_options)  // applied after --vo
    if (kv.first == "vo")
      vo = kv.second;
  return vo.substr(0, vo.find(',')) != "null";
}

bool loadfile_takes_index(const std::string &mpv_version)
{
  size_t p = mpv_version.find_first_of("0123456789");
  int major = 0, minor = 0;
  if (p == std::string::npos ||
      std::sscanf(mpv_version.c_str() + p, "%d.%d", &major, &minor) != 2)
    return true;
  return major > 0 || minor >= 38;
}

} // namespace vdrfe
