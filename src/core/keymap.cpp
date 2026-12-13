// SPDX-License-Identifier: GPL-2.0-or-later
#include "keymap.h"

#include <cstdint>
#include <cstdio>
#include <map>

namespace vdrfe {

namespace {

const std::map<std::string, std::string> &named_keys()
{
  static const std::map<std::string, std::string> m = {
    {"UP", "Up"}, {"DOWN", "Down"}, {"LEFT", "Left"}, {"RIGHT", "Right"},
    {"ENTER", "Return"}, {"KP_ENTER", "KP_Enter"}, {"ESC", "Escape"},
    {"BS", "BackSpace"}, {"TAB", "Tab"}, {"SPACE", "space"},
    {"DEL", "Delete"}, {"INS", "Insert"}, {"HOME", "Home"}, {"END", "End"},
    {"PGUP", "Prior"}, {"PGDWN", "Next"}, {"PRINT", "Print"},
    {"CANCEL", "Cancel"}, {"MENU", "Menu"},
    {"KP0", "KP_0"}, {"KP1", "KP_1"}, {"KP2", "KP_2"}, {"KP3", "KP_3"},
    {"KP4", "KP_4"}, {"KP5", "KP_5"}, {"KP6", "KP_6"}, {"KP7", "KP_7"},
    {"KP8", "KP_8"}, {"KP9", "KP_9"}, {"KP_DEC", "KP_Decimal"},
    {"KP_DEL", "KP_Delete"}, {"KP_INS", "KP_Insert"},
    {"KP_ADD", "KP_Add"}, {"KP_SUBTRACT", "KP_Subtract"},
    {"KP_MULTIPLY", "KP_Multiply"}, {"KP_DIVIDE", "KP_Divide"},
    {"KP_HOME", "KP_Home"}, {"KP_END", "KP_End"}, {"KP_PGUP", "KP_Prior"},
    {"KP_PGDWN", "KP_Next"}, {"KP_UP", "KP_Up"}, {"KP_DOWN", "KP_Down"},
    {"KP_LEFT", "KP_Left"}, {"KP_RIGHT", "KP_Right"}, {"KP_BEGIN", "KP_Begin"},
    // multimedia keys
    {"PLAY", "XF86AudioPlay"}, {"PAUSE", "XF86AudioPause"},
    {"PLAYPAUSE", "XF86AudioPlay"}, {"PLAYONLY", "XF86AudioPlay"},
    {"PAUSEONLY", "XF86AudioPause"}, {"STOP", "XF86AudioStop"},
    {"FORWARD", "XF86AudioForward"}, {"REWIND", "XF86AudioRewind"},
    {"NEXT", "XF86AudioNext"}, {"PREV", "XF86AudioPrev"},
    {"VOLUME_UP", "XF86AudioRaiseVolume"}, {"VOLUME_DOWN", "XF86AudioLowerVolume"},
    {"MUTE", "XF86AudioMute"}, {"RECORD", "XF86AudioRecord"},
    {"HOMEPAGE", "XF86HomePage"}, {"WWW", "XF86WWW"}, {"MAIL", "XF86Mail"},
    {"FAVORITES", "XF86Favorites"}, {"SEARCH", "XF86Search"},
    {"SLEEP", "XF86Sleep"}, {"POWER", "XF86PowerOff"},
    {"CHANNEL_UP", "XF86ChannelUp"}, {"CHANNEL_DOWN", "XF86ChannelDown"},
    {"TOOLS", "XF86Tools"}, {"ZOOMIN", "XF86ZoomIn"}, {"ZOOMOUT", "XF86ZoomOut"},
  };
  return m;
}

const char *const kAsciiNames[] = {
  // 0x20 .. 0x7e
  "space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand",
  "apostrophe", "parenleft", "parenright", "asterisk", "plus", "comma", "minus",
  "period", "slash", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "colon",
  "semicolon", "less", "equal", "greater", "question", "at", "A", "B", "C", "D",
  "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T",
  "U", "V", "W", "X", "Y", "Z", "bracketleft", "backslash", "bracketright",
  "asciicircum", "underscore", "grave", "a", "b", "c", "d", "e", "f", "g", "h",
  "i", "j", "k", "l", "m", "n", "o", "p", "q", "r", "s", "t", "u", "v", "w", "x",
  "y", "z", "braceleft", "bar", "braceright", "asciitilde",
};

const char *const kLatin1Names[] = {
  // 0xa0 .. 0xff
  "nobreakspace", "exclamdown", "cent", "sterling", "currency", "yen",
  "brokenbar", "section", "diaeresis", "copyright", "ordfeminine",
  "guillemotleft", "notsign", "hyphen", "registered", "macron", "degree",
  "plusminus", "twosuperior", "threesuperior", "acute", "mu", "paragraph",
  "periodcentered", "cedilla", "onesuperior", "masculine", "guillemotright",
  "onequarter", "onehalf", "threequarters", "questiondown", "Agrave", "Aacute",
  "Acircumflex", "Atilde", "Adiaeresis", "Aring", "AE", "Ccedilla", "Egrave",
  "Eacute", "Ecircumflex", "Ediaeresis", "Igrave", "Iacute", "Icircumflex",
  "Idiaeresis", "ETH", "Ntilde", "Ograve", "Oacute", "Ocircumflex", "Otilde",
  "Odiaeresis", "multiply", "Oslash", "Ugrave", "Uacute", "Ucircumflex",
  "Udiaeresis", "Yacute", "THORN", "ssharp", "agrave", "aacute", "acircumflex",
  "atilde", "adiaeresis", "aring", "ae", "ccedilla", "egrave", "eacute",
  "ecircumflex", "ediaeresis", "igrave", "iacute", "icircumflex", "idiaeresis",
  "eth", "ntilde", "ograve", "oacute", "ocircumflex", "otilde", "odiaeresis",
  "division", "oslash", "ugrave", "uacute", "ucircumflex", "udiaeresis",
  "yacute", "thorn", "ydiaeresis",
};

// Decode a single UTF-8 code point; returns -1 if `s` is not exactly one.
long single_codepoint(const std::string &s)
{
  if (s.empty())
    return -1;
  const auto *p = reinterpret_cast<const unsigned char *>(s.data());
  size_t n = s.size();
  long cp;
  size_t len;
  if (p[0] < 0x80) { cp = p[0]; len = 1; }
  else if ((p[0] & 0xe0) == 0xc0) { cp = p[0] & 0x1f; len = 2; }
  else if ((p[0] & 0xf0) == 0xe0) { cp = p[0] & 0x0f; len = 3; }
  else if ((p[0] & 0xf8) == 0xf0) { cp = p[0] & 0x07; len = 4; }
  else return -1;
  if (n != len)
    return -1;
  for (size_t i = 1; i < len; i++) {
    if ((p[i] & 0xc0) != 0x80)
      return -1;
    cp = (cp << 6) | (p[i] & 0x3f);
  }
  return cp;
}

} // namespace

KeyCombo split_mpv_key(const std::string &name)
{
  KeyCombo k;
  std::string rest = name;
  for (;;) {
    size_t plus = rest.find('+');
    // a lone "+" or a trailing "+" is the key itself
    if (plus == std::string::npos || plus == 0 || plus + 1 >= rest.size())
      break;
    std::string mod = rest.substr(0, plus);
    if (mod == "Ctrl") k.ctrl = true;
    else if (mod == "Alt") k.alt = true;
    else if (mod == "Shift") k.shift = true;
    else if (mod == "Meta") k.meta = true;
    else break;
    rest = rest.substr(plus + 1);
  }
  k.base = rest;
  return k;
}

std::optional<std::string> mpv_base_to_xkeysym(const std::string &base)
{
  auto &named = named_keys();
  auto it = named.find(base);
  if (it != named.end())
    return it->second;

  // F1 .. F24
  if (base.size() >= 2 && base[0] == 'F' && base[1] >= '1' && base[1] <= '9') {
    int n = 0;
    if (std::sscanf(base.c_str() + 1, "%d", &n) == 1 && n >= 1 && n <= 35 &&
        std::to_string(n) == base.substr(1))
      return base;
  }

  if (base == "SHARP")
    return std::string("numbersign");
  if (base == "PLUS")
    return std::string("plus");

  long cp = single_codepoint(base);
  if (cp >= 0x20 && cp <= 0x7e)
    return std::string(kAsciiNames[cp - 0x20]);
  if (cp >= 0xa0 && cp <= 0xff)
    return std::string(kLatin1Names[cp - 0xa0]);
  if (cp == 0x20ac)
    return std::string("EuroSign");
  if (cp > 0xff) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "U%04lX", cp);
    return std::string(buf);
  }
  return std::nullopt;
}

std::optional<std::string> mpv_to_xkeysym(const std::string &mpv_name)
{
  KeyCombo k = split_mpv_key(mpv_name);
  auto ks = mpv_base_to_xkeysym(k.base);
  if (!ks)
    return std::nullopt;
  // vdr-sxfe only reports Alt (Mod1) and Ctrl; Shift is part of the keysym.
  std::string prefix;
  if (k.alt)
    prefix += "Alt+";
  if (k.ctrl)
    prefix += "Ctrl+";
  return prefix + *ks;
}

std::optional<std::string> mpv_to_vdr_key(const std::string &mpv_name)
{
  static const std::map<std::string, std::string> m = {
    {"UP", "Up"}, {"DOWN", "Down"}, {"LEFT", "Left"}, {"RIGHT", "Right"},
    {"KP_UP", "Up"}, {"KP_DOWN", "Down"}, {"KP_LEFT", "Left"}, {"KP_RIGHT", "Right"},
    {"ENTER", "Ok"}, {"KP_ENTER", "Ok"},
    {"ESC", "Back"}, {"BS", "Back"},
    {"m", "Menu"}, {"MENU", "Menu"}, {"HOME", "Menu"}, {"HOMEPAGE", "Menu"},
    {"F1", "Red"}, {"F2", "Green"}, {"F3", "Yellow"}, {"F4", "Blue"},
    {"i", "Info"}, {"F5", "Info"},
    {"SPACE", "Play/Pause"}, {"PLAYPAUSE", "Play/Pause"},
    {"PLAY", "Play"}, {"PLAYONLY", "Play"}, {"PAUSE", "Pause"}, {"PAUSEONLY", "Pause"},
    {"STOP", "Stop"}, {"s", "Stop"},
    {"RECORD", "Record"}, {"r", "Record"},
    {"FORWARD", "FastFwd"}, {".", "FastFwd"}, {"REWIND", "FastRew"}, {",", "FastRew"},
    {"NEXT", "Next"}, {"PREV", "Prev"},
    {"PGUP", "Channel+"}, {"PGDWN", "Channel-"},
    {"CHANNEL_UP", "Channel+"}, {"CHANNEL_DOWN", "Channel-"},
    {"p", "PrevChannel"},
    {"VOLUME_UP", "Volume+"}, {"+", "Volume+"}, {"PLUS", "Volume+"}, {"KP_ADD", "Volume+"},
    {"VOLUME_DOWN", "Volume-"}, {"-", "Volume-"}, {"KP_SUBTRACT", "Volume-"},
    {"MUTE", "Mute"}, {"F10", "Mute"},
    {"a", "Audio"}, {"t", "Subtitles"},
    {"e", "Schedule"}, {"c", "Channels"}, {"w", "Timers"}, {"l", "Recordings"},
    {"o", "Setup"}, {"k", "Commands"},
    {"POWER", "Power"},
  };
  KeyCombo k = split_mpv_key(mpv_name);
  if (k.ctrl || k.alt || k.meta)
    return std::nullopt;
  auto it = m.find(k.base);
  if (it != m.end())
    return it->second;
  if (k.base.size() == 1 && k.base[0] >= '0' && k.base[0] <= '9')
    return k.base;
  if (k.base.size() == 3 && k.base[0] == 'K' && k.base[1] == 'P' && k.base[2] >= '0' &&
      k.base[2] <= '9')
    return std::string(1, k.base[2]);
  return std::nullopt;
}

std::vector<std::string> mpv_bindable_keys()
{
  std::vector<std::string> base;
  for (const auto &kv : named_keys())
    base.push_back(kv.first);
  for (int i = 1; i <= 24; i++)
    base.push_back("F" + std::to_string(i));
  for (int c = 0x21; c <= 0x7e; c++) {
    if (c == '#')
      base.push_back("SHARP");  // '#' starts a comment in input.conf syntax
    else
      base.push_back(std::string(1, char(c)));
  }
  // Latin-1 letters (UTF-8 encoded)
  for (int c = 0xa1; c <= 0xff; c++) {
    std::string s;
    s += char(0xc0 | (c >> 6));
    s += char(0x80 | (c & 0x3f));
    base.push_back(s);
  }

  std::vector<std::string> all = base;
  for (const auto &b : base) {
    all.push_back("Ctrl+" + b);
    all.push_back("Alt+" + b);
    all.push_back("Alt+Ctrl+" + b);
  }
  // Shifted named keys (Shift is dropped when mapping, like vdr-sxfe)
  for (const auto &kv : named_keys())
    all.push_back("Shift+" + kv.first);
  for (int i = 1; i <= 24; i++)
    all.push_back("Shift+F" + std::to_string(i));
  return all;
}

} // namespace vdrfe
