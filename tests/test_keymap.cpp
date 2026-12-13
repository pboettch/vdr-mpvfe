// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "keymap.h"

#include <set>

using namespace vdrfe;

TEST(split_modifiers)
{
  auto k = split_mpv_key("Ctrl+Alt+x");
  CHECK(k.ctrl && k.alt && !k.shift);
  CHECK_EQ(k.base, std::string("x"));
  CHECK_EQ(split_mpv_key("+").base, std::string("+"));
  CHECK_EQ(split_mpv_key("Ctrl++").base, std::string("+"));
  CHECK(split_mpv_key("Ctrl++").ctrl);
  CHECK_EQ(split_mpv_key("Shift+UP").base, std::string("UP"));
}

TEST(xkeysym_names_match_vdr_sxfe)
{
  CHECK_EQ(*mpv_to_xkeysym("UP"), std::string("Up"));
  CHECK_EQ(*mpv_to_xkeysym("ENTER"), std::string("Return"));
  CHECK_EQ(*mpv_to_xkeysym("ESC"), std::string("Escape"));
  CHECK_EQ(*mpv_to_xkeysym("BS"), std::string("BackSpace"));
  CHECK_EQ(*mpv_to_xkeysym("PGUP"), std::string("Prior"));
  CHECK_EQ(*mpv_to_xkeysym("PGDWN"), std::string("Next"));
  CHECK_EQ(*mpv_to_xkeysym("F12"), std::string("F12"));
  CHECK_EQ(*mpv_to_xkeysym("a"), std::string("a"));
  CHECK_EQ(*mpv_to_xkeysym("A"), std::string("A"));
  CHECK_EQ(*mpv_to_xkeysym("5"), std::string("5"));
  CHECK_EQ(*mpv_to_xkeysym("KP5"), std::string("KP_5"));
  CHECK_EQ(*mpv_to_xkeysym("SPACE"), std::string("space"));
  CHECK_EQ(*mpv_to_xkeysym("SHARP"), std::string("numbersign"));
  CHECK_EQ(*mpv_to_xkeysym("+"), std::string("plus"));
  CHECK_EQ(*mpv_to_xkeysym("é"), std::string("eacute"));
  CHECK_EQ(*mpv_to_xkeysym("€"), std::string("EuroSign"));
  // modifiers: Alt before Ctrl, Shift dropped (like vdr-sxfe)
  CHECK_EQ(*mpv_to_xkeysym("Ctrl+Alt+x"), std::string("Alt+Ctrl+x"));
  CHECK_EQ(*mpv_to_xkeysym("Shift+UP"), std::string("Up"));
  CHECK(!mpv_to_xkeysym("MBTN_LEFT"));
  CHECK(!mpv_to_xkeysym("F0"));
}

TEST(direct_vdr_keys)
{
  CHECK_EQ(*mpv_to_vdr_key("ENTER"), std::string("Ok"));
  CHECK_EQ(*mpv_to_vdr_key("F1"), std::string("Red"));
  CHECK_EQ(*mpv_to_vdr_key("7"), std::string("7"));
  CHECK_EQ(*mpv_to_vdr_key("KP3"), std::string("3"));
  CHECK_EQ(*mpv_to_vdr_key("PGUP"), std::string("Channel+"));
  CHECK(!mpv_to_vdr_key("Ctrl+m"));
  CHECK(!mpv_to_vdr_key("z"));
}

TEST(bindable_keys_are_unique_and_mappable)
{
  auto keys = mpv_bindable_keys();
  std::set<std::string> s(keys.begin(), keys.end());
  CHECK_EQ(s.size(), keys.size());
  CHECK(s.count("UP") && s.count("Ctrl+a") && s.count("F24"));
  for (const auto &k : keys)
    CHECK(mpv_to_xkeysym(k).has_value());
}
