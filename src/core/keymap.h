// SPDX-License-Identifier: GPL-2.0-or-later
//
// Keyboard mapping from mpv key names to what the VDR server expects.
//
// Two modes:
//  * XKeySym (default): send "KEY XKeySym <X keysym name>", exactly like
//    vdr-sxfe does. Existing remote.conf entries ("XKeySym.Up ...") keep
//    working and VDR's key learning works as usual.
//  * Direct: send VDR key names ("KEY Menu"), no remote.conf needed.
#pragma once

#include <optional>
#include <string>
#include <vector>

namespace vdrfe {

enum class KeyMode { XKeySym, Direct };

struct KeyCombo {
  bool ctrl  = false;
  bool alt   = false;
  bool shift = false;
  bool meta  = false;
  std::string base;  // mpv base key name, e.g. "UP", "a", "F1"
};

// Split an mpv key name such as "Ctrl+Alt+x" into modifiers and base key.
KeyCombo split_mpv_key(const std::string &name);

// X keysym name for an mpv base key ("UP" -> "Up", "a" -> "a", "#" -> "numbersign").
std::optional<std::string> mpv_base_to_xkeysym(const std::string &base);

// Full XKeySym key as vdr-sxfe sends it ("Alt+Ctrl+x", "Up", "A").
std::optional<std::string> mpv_to_xkeysym(const std::string &mpv_name);

// Direct VDR key name ("UP" -> "Up", "ENTER" -> "Ok", "F1" -> "Red").
std::optional<std::string> mpv_to_vdr_key(const std::string &mpv_name);

// All mpv key names the client binds (base keys plus Ctrl/Alt variants).
std::vector<std::string> mpv_bindable_keys();

} // namespace vdrfe
