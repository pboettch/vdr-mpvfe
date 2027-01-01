// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "options.h"

#include <string>
#include <utility>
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
  // as vdr-sxfe is often run: value glued to -g, negative offset, -vvvv
  Options o;
  CHECK_EQ(parse({"vdr", "-g960x540+1600+-40", "-vvvv"}, o), 0);
  CHECK_EQ(o.host, std::string("vdr"));
  CHECK_EQ(window_geometry(o), std::string("960x540+1600+-40"));
  CHECK_EQ(o.verbose, 4);

  Options n;
  CHECK_EQ(parse({"-w800", "-h450", "-v", "-v"}, n), 0);
  CHECK_EQ(window_geometry(n), std::string("800x450"));
  CHECK_EQ(n.verbose, 2);

  CHECK(o.border);
  Options b;
  CHECK_EQ(parse({"--no-border"}, b), 0);
  CHECK(!b.border);

  Options v;  // no -V: mpv names its outputs itself (--vo)
  CHECK_EQ(parse({"-V", "opengl"}, v), 2);
}

namespace {

using Kv = std::vector<std::pair<std::string, std::string>>;

Kv window_opts(std::vector<std::string> args)
{
  Options o;
  CHECK_EQ(parse(args, o), 0);
  return window_mpv_options(o);
}

} // namespace

TEST(options_passthrough)
{
  Options o;
  CHECK_EQ(parse({"vdr"}, o), 0);
  CHECK(o.passthrough.empty());  // mpv decodes everything

  Options a;  // alone: AC3, and the next argument stays the host
  CHECK_EQ(parse({"--passthrough", "vdr"}, a), 0);
  CHECK_EQ(a.passthrough, std::string("ac3"));
  CHECK_EQ(a.host, std::string("vdr"));

  Options l;
  CHECK_EQ(parse({"--passthrough=ac3,eac3,dts-hd"}, l), 0);
  CHECK_EQ(l.passthrough, std::string("ac3,eac3,dts-hd"));

  CHECK(audio_mpv_options(o).empty());
  Options ao;
  CHECK_EQ(parse({"--ao=alsa"}, ao), 0);
  CHECK(audio_mpv_options(ao) == Kv({{"ao", "alsa,"}}));
#ifndef _WIN32
  // PulseAudio, no fallback to other drivers, no pause of the output
  CHECK(audio_mpv_options(a) == Kv({{"ao", "pulse,alsa"}, {"audio-spdif", "ac3"},
                                    {"audio-stream-silence", "yes"}}));
  Options pa;
  CHECK_EQ(parse({"--passthrough", "--ao=alsa"}, pa), 0);
  CHECK(audio_mpv_options(pa) == Kv({{"ao", "alsa"}, {"audio-spdif", "ac3"},
                                     {"audio-stream-silence", "yes"}}));
#endif

  Options bad;
  CHECK_EQ(parse({"--passthrough=ac3,mp2"}, bad), 2);
  CHECK_EQ(parse({"--passthrough="}, bad), 2);
  CHECK_EQ(parse({"--passthrough=ac3,"}, bad), 2);
}

TEST(options_window_mpv_options)
{
  CHECK(window_opts({}) == Kv({{"autofit", "1280x720"}}));
  // a position alone keeps the default size
  CHECK(window_opts({"-g", "+10+10"}) == Kv({{"geometry", "+10+10"}, {"autofit", "1280x720"}}));
  CHECK(window_opts({"-g", "50%:50%"}) == Kv({{"geometry", "50%:50%"}, {"autofit", "1280x720"}}));
  CHECK(window_opts({"-g", "800x450+10+10"}) == Kv({{"geometry", "800x450+10+10"}}));
  CHECK(window_opts({"-h", "576"}) == Kv({{"geometry", "x576"}}));
  CHECK(window_opts({"-f", "--no-border"}) ==
        Kv({{"fullscreen", "yes"}, {"border", "no"}, {"autofit", "1280x720"}}));
}

TEST(options_geometry_x_y_form)
{
  CHECK(geometry_has_position("50%:50%"));
  CHECK(geometry_has_position("10:20"));
  CHECK(!geometry_has_position("50%"));
  CHECK(!geometry_has_position(""));
  Options o;  // -w/-h cannot be combined with the X:Y form
  CHECK_EQ(parse({"-g", "50%:50%", "-w", "800"}, o), 2);
}

TEST(options_driver_fallback)
{
  CHECK_EQ(mpv_driver_list("gpu-next"), std::string("gpu-next,"));
  CHECK_EQ(mpv_driver_list("pipewire,"), std::string("pipewire,"));
  CHECK_EQ(mpv_driver_list(""), std::string());
}

TEST(options_xwayland_only_for_a_position)
{
  Options pos;
  CHECK_EQ(parse({"-g", "640x360+200+150"}, pos), 0);
  CHECK(use_xwayland(pos, true, true));
  CHECK(!use_xwayland(pos, false, true));  // X11 session
  CHECK(!use_xwayland(pos, true, false));  // no Xwayland

  Options size;
  CHECK_EQ(parse({"-g", "640x360"}, size), 0);
  CHECK(!use_xwayland(size, true, true));
  Options xy;
  CHECK_EQ(parse({"-g", "10:10"}, xy), 0);
  CHECK(use_xwayland(xy, true, true));

  // the user chose the output
  for (auto args : std::vector<std::vector<std::string>>{
           {"-g", "+0+0", "--vo=null"},
           {"-g", "+0+0", "--vo", "dmabuf-wayland"},
           {"-g", "+0+0", "-o", "gpu-context=wayland"},
           {"-g", "+0+0", "-o", "vo=x11"}}) {
    Options o;
    CHECK_EQ(parse(args, o), 0);
    CHECK(!use_xwayland(o, true, true));
  }
}

TEST(options_reject_bad_size)
{
  Options o;
  CHECK_EQ(parse({"-w", "abc"}, o), 2);
  Options z;
  CHECK_EQ(parse({"--height=0"}, z), 2);
}

TEST(options_mpv_loadfile_syntax_by_version)
{
  CHECK(!loadfile_takes_index("mpv 0.37.0"));  // Ubuntu 24.04
  CHECK(!loadfile_takes_index("mpv v0.36.0-dirty"));
  CHECK(loadfile_takes_index("mpv 0.38.0"));
  CHECK(loadfile_takes_index("mpv v0.42.0"));
  CHECK(loadfile_takes_index("mpv 1.0.0"));
  CHECK(loadfile_takes_index("mpv git-unknown"));
}

TEST(options_window_unless_null_output)
{
  Options def;
  CHECK_EQ(parse({"vdr"}, def), 0);
  CHECK(opens_window(def));
  Options gpu;
  CHECK_EQ(parse({"--vo=gpu-next", "vdr"}, gpu), 0);
  CHECK(opens_window(gpu));
  Options null;
  CHECK_EQ(parse({"--vo=null", "vdr"}, null), 0);
  CHECK(!opens_window(null));
  Options list;
  CHECK_EQ(parse({"--vo=null,", "vdr"}, list), 0);
  CHECK(!opens_window(list));
  Options opt;  // -o is applied after --vo
  CHECK_EQ(parse({"--vo=null", "-o", "vo=gpu", "vdr"}, opt), 0);
  CHECK(opens_window(opt));
  Options opt_null;
  CHECK_EQ(parse({"-o", "vo=null", "vdr"}, opt_null), 0);
  CHECK(!opens_window(opt_null));
}
