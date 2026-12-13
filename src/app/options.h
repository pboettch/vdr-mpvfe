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
  std::string geometry;        // mpv --geometry / --autofit value
  std::string hwdec = "auto-safe";
  std::string vo;
  std::string ao;
  std::string title = "VDR";
  KeyMode     keymode = KeyMode::XKeySym;
  bool        hotkeys = true;  // F11 / double click: fullscreen
  bool        reconnect = true;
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

} // namespace vdrfe
