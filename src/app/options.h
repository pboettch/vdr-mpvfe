// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "keymap.h"

#include <string>
#include <utility>
#include <vector>

namespace vdrfe {

struct Options {
  std::string host;            // empty: auto discovery
  int         port = 37890;
  bool        fullscreen = false;
  bool        border = true;   // window decorations (title bar)
  std::string geometry;        // --geometry as given (mpv syntax)
  int         width = 0;       // --width / --height override the size
  int         height = 0;     // of --geometry (0: not given)
  std::string hwdec = "auto-safe";
  std::string vo;
  std::string ao;
  std::string passthrough;     // codecs mpv passes undecoded (audio-spdif)
  std::string title = "VDR";
  KeyMode     keymode = KeyMode::XKeySym;
  bool        hotkeys = true;  // F11 / double click: fullscreen, Esc / Ctrl+Q: quit
  bool        reconnect = true;
  bool        server_ext = true;  // ask a mpvfe server for its extensions
  bool        use_mpv_config = false;
  int         verbose = 0;
  std::vector<std::pair<std::string, std::string>> mpv_options;

  // testing aids
  std::string osd_dump;        // write composed OSD as PPM/PAM files here
  std::string script_keys;     // comma separated mpv key names to "press"
  double      exit_after = 0;  // seconds, 0 = run until closed
  std::string stream_dump;     // write the stream of every generation here
  std::string screenshot;      // window screenshot (video + OSD) ...
  double      screenshot_at = 0;  // ... taken after this many seconds
};

// Parse command line. Returns 0 to continue, otherwise the exit code
// (help/version printed, or a usage error).
int parse_options(int argc, char **argv, Options &o);

// mpv --geometry value from --geometry, --width and --height ("" = none).
std::string window_geometry(const Options &o);

// Does the geometry place the window (+X+Y part, or the X:Y form)?
bool geometry_has_position(const std::string &geometry);

// mpv options for the window (fullscreen, border, geometry, default size).
std::vector<std::pair<std::string, std::string>> window_mpv_options(const Options &o);

// Check a --passthrough codec list (ac3,eac3,dts,dts-hd,truehd); on error
// returns the offending entry.
bool valid_passthrough(const std::string &codecs, std::string &bad);

// --vo/--ao value for mpv: with a trailing comma, so that mpv uses its own
// choice when the named driver does not exist or fails.
std::string mpv_driver_list(const std::string &name);

// mpv options for the audio output: ao, and for --passthrough audio-spdif
// with the output it works through (PulseAudio; mpv's pipewire output and
// its fallbacks stall) and no pause of the output (see lessons).
std::vector<std::pair<std::string, std::string>> audio_mpv_options(const Options &o);

// Open the window through X11 (Xwayland)? A Wayland window cannot choose its
// position. wayland/x11: WAYLAND_DISPLAY / DISPLAY are set.
bool use_xwayland(const Options &o, bool wayland, bool x11);

// Does mpv open a window? Not with --vo=null (or -o vo=null, which wins).
bool opens_window(const Options &o);

// Does this mpv (its "mpv-version" property, e.g. "mpv v0.42.0" or
// "mpv 0.37.0") take the loadfile index argument (mpv >= 0.38)? Unknown
// versions are assumed new.
bool loadfile_takes_index(const std::string &mpv_version);

} // namespace vdrfe
