// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "options.h"

#include <string>
#include <vector>

using namespace vdrfe;

namespace {

int parse(std::vector<std::string> args, Options &o)
{
  args.insert(args.begin(), "vdr-mpvfe");
  std::vector<char *> argv;
  for (auto &a : args)
    argv.push_back(&a[0]);
  return parse_options(int(argv.size()), argv.data(), o);
}

} // namespace

TEST(options_geometry_like_vdr_sxfe)
{
  Options o;
  CHECK_EQ(parse({"-g", "800x450+100+50", "host"}, o), 0);
  CHECK_EQ(window_geometry(o), std::string("800x450+100+50"));
  CHECK(geometry_has_position(window_geometry(o)));
  CHECK_EQ(o.host, std::string("host"));

  Options s;  // -w/-h as vdr-sxfe; they override the size of --geometry
  CHECK_EQ(parse({"--geometry=800x450+100+50", "-w", "1920", "--height=1080"}, s), 0);
  CHECK_EQ(window_geometry(s), std::string("1920x1080+100+50"));

  Options w;
  CHECK_EQ(parse({"--width", "1024"}, w), 0);
  CHECK_EQ(window_geometry(w), std::string("1024"));
  CHECK(!geometry_has_position(window_geometry(w)));

  Options h;
  CHECK_EQ(parse({"-h", "576"}, h), 0);
  CHECK_EQ(window_geometry(h), std::string("x576"));

  Options gh;  // -h keeps the width of --geometry
  CHECK_EQ(parse({"-g", "800x450+10+20", "-h", "576"}, gh), 0);
  CHECK_EQ(window_geometry(gh), std::string("800x576+10+20"));

  Options p;  // position only, counted from the right/bottom
  CHECK_EQ(parse({"-g", "-0-0"}, p), 0);
  CHECK_EQ(window_geometry(p), std::string("-0-0"));
  CHECK(geometry_has_position(window_geometry(p)));

  Options none;
  CHECK_EQ(parse({}, none), 0);
  CHECK_EQ(window_geometry(none), std::string());
}

TEST(options_vdr_sxfe_command_line)
{
  // as vdr-sxfe is run: value glued to -g, negative offset, -V driver, -vvvv
  Options o;
  CHECK_EQ(parse({"vdr", "-g966x543+1596+-40", "-V", "opengl", "-vvvv"}, o), 0);
  CHECK_EQ(o.host, std::string("vdr"));
  CHECK_EQ(window_geometry(o), std::string("966x543+1596+-40"));
  CHECK_EQ(o.vo, std::string());  // mpv's choice
  CHECK_EQ(o.verbose, 4);

  Options n;
  CHECK_EQ(parse({"-Vnone", "-w800", "-h450", "-v", "-v"}, n), 0);
  CHECK_EQ(n.vo, std::string("null"));
  CHECK_EQ(window_geometry(n), std::string("800x450"));
  CHECK_EQ(n.verbose, 2);

  CHECK(o.border);
  Options b;
  CHECK_EQ(parse({"--no-border"}, b), 0);
  CHECK(!b.border);

  Options g;
  CHECK_EQ(parse({"--video=gpu-next"}, g), 0);
  CHECK_EQ(g.vo, std::string("gpu-next"));
}

TEST(options_reject_bad_size)
{
  Options o;
  CHECK_EQ(parse({"-w", "abc"}, o), 2);
  Options z;
  CHECK_EQ(parse({"--height=0"}, z), 2);
}
