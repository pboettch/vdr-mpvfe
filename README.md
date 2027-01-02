# vdr-mpvfe

A modern remote frontend for [VDR](https://www.tvdr.de/), built on
[libmpv](https://mpv.io/). It replaces `vdr-sxfe`: it shows the TV picture
**and VDR's own OSD** (menus, skins, replay display, subtitles) and sends
the keyboard to VDR, so VDR is controlled exactly as with `vdr-sxfe`.

Why: `vdr-sxfe` depends on xine-lib, which is barely maintained. mpv brings
current hardware decoding (VA-API, VDPAU, NVDEC, D3D11), good
deinterlacing, Wayland, X11, Windows and macOS support.

Two parts, both in this repository:

* **the client `vdr-mpvfe`** talks to the stock
  [vdr-plugin-xineliboutput](https://sourceforge.net/projects/xineliboutput/)
  (VDR 2.6 and 2.8, xineliboutput 2.3, TCP transport): no change on the
  server;
* **the server plugin `mpvfe`** (optional, experimental, [`plugin/`](plugin))
  replaces xineliboutput's server side with the same protocol and port, so
  vdr-sxfe keeps working. Together with vdr-mpvfe it removes the
  server-side limits listed below: the best results come from both.

## Features

Client, with either server plugin:

* live TV and replay: H.264, HEVC and MPEG-2 video; AC-3, E-AC-3, AAC and
  MP2 audio; recordings of VDR before 1.7 (PES format)
* VDR's OSD (palette and true-color skins; 32-bit ARGB is announced to the
  server), scaled to the window and blended over the video
* keyboard: vdr-sxfe compatible (`XKeySym`, existing `remote.conf` entries
  keep working) or VDR key names directly
* pause, fast forward and fast rewind with pictures (keyframe trick play),
  jumps, still pictures, audio track changes, channel switching (~0.2 s
  plus the wait for the next keyframe)
* Dolby/DTS passthrough to a receiver (`--passthrough`, S/PDIF or HDMI)
  through PulseAudio; measured with AC-3 over HDMI on PipeWire 1.4 / mpv
  0.40, including pause, fast forward/rewind (silent frames keep the output
  open, as xine did) and jumps
* VDR 2.8 jump to the last cut mark (key 9) and Play with "Pause at last
  mark" or "Skip edited parts": plays up to the mark and pauses there (with
  earlier versions the picture stayed black until a second Play)
* slow links (VPN, DSL): VDR's position requests are answered ahead of
  time, so replay should not stall where VDR 2.8 asks once per frame
  (before the last cut mark); tested against the mock's model of VDR 2.8
  over a slow link. On a LAN, VDR 2.8.4 asked 450-1000 times a second there
  and replay ran at normal speed after the first picture stood for about
  2 s. Against a real VDR 2.6.9 with answers delayed 40 ms, VDR got its
  position ~500 times a second instead of 23
* automatic reconnect, server discovery on the LAN
* Linux (Wayland, X11), Windows and macOS builds (macOS: playback
  reported to work with `--vo=gpu-next`)

With the mpvfe server plugin, measured in the container test bench (VDR
2.6.9 and 2.8.4, generated 2 min recordings) and on a real VDR 2.8.4:

* `CLOCK`: VDR takes the replay position from the picture the client
  shows; `PACE`: VDR reads at most 3 s of playing time ahead. VDR's
  progress display stays within 0.1 s of the picture (xineliboutput: 57 s
  ahead for SD at 1 Mbit/s, 4-6 s for HD), and Play after pause, fast
  forward or rewind resumes on the picture shown
* smooth fast forward/rewind, also with interlaced H.264 HD coded as
  fields (PAFF; about 28 pictures a second)
* live TV (channel switches, joining a running channel) shows the first
  picture within 0.2-1.4 s
* several clients: `--clock-client` picks the one whose position counts;
  xine frontends (vdr-sxfe, checked with vdr-fbfe) work alone and next to
  vdr-mpvfe, get the timing master role as with xineliboutput, and a true
  color OSD reduced to 256 colors if their video driver has no ARGB
  overlays
* a client that takes none of its data for 10 s (a suspended machine, a
  hung process) is closed, so it cannot stop replay for the others;
  vdr-mpvfe reconnects by itself
* a client that takes its data but shows no picture (for instance when its
  audio output does not start) does not hold replay: after 5 s the plugin
  follows another client
* a client that connects while a menu is open gets all of it
* cutting marks, still pictures, jumps and PES recordings checked as well

## Known limitations

* not supported: xineliboutput's media player (`PLAYFILE`: playing
  files/DVDs through the server), picture-in-picture, screenshots for VDR
  (`GRAB`), UDP/RTP transports (TCP only); the mpvfe plugin has no local
  frontend (xineliboutput's `--local`)
* interlaced HEVC coded as fields (some HD channels on Astra 19.2E) shows
  half-height pictures without deinterlacing: ffmpeg does not pair HEVC
  fields
* a frontend that connects to a paused replay shows the OSD but no
  picture: VDR sends nothing while paused. After Play, replay goes on 4 s
  (VDR 2.8.4) to 8 s (VDR 2.6.9) after the paused picture (mpvfe plugin)
* keys 1/3 (VDR's adaptive skip) do nothing when the jump would end before
  the start of the recording: VDR's `SkipFrames()` finds no keyframe there
  and stays where it is (Green/Yellow stop at the start). VDR behaviour,
  vdr-sxfe has it too

With xineliboutput (server-side limits the mpvfe plugin removes):

* several frontends: xineliboutput asks every frontend for the playback
  position (`GETSTC`) and takes the first answer. VDR resumes after fast
  forward/rewind, and saves the resume point, there, so it follows the
  fastest frontend (one on the VDR machine itself always wins). With
  `vdr-sxfe` there, replay resumed up to ~25 s away from the picture shown,
  or where trick play started; with vdr-mpvfe as the only frontend it
  resumes within a second
* VDR's progress display runs ahead of the picture when more than 1024
  frames sit between VDR and the screen (VDR forgets older ones): 13 MB of
  an SD MPEG-2 recording. On a LAN about 11.5 MB are in flight; a link that
  buffers a few MB more (seen with a test proxy) makes it race after every
  jump
* a frontend that connects (or reconnects) while a true-color OSD is open
  shows only what VDR redraws next, not the whole menu; vdr-sxfe has the
  same problem
* fast rewind into the start of an HD recording: VDR sends its last
  buffered pictures very slowly, so replay continues after about 4.5 s from
  the earliest picture sent, which can be ~20 s into the recording
* VDR 2.8 with "Pause at last mark": Play from the last cut mark takes
  about 2 s on a LAN (5 s over 40 ms round trip) until the picture there is
  shown, as VDR sends little while it polls on every frame

Passthrough: list only codecs the audio output takes. When it refuses one
(an E-AC-3 track on an output that only takes AC-3), mpv switches to
decoding but playback then stops. `pactl list sinks` ("Formats") shows
what an output takes. mpv's own PipeWire output stalls with passthrough,
so `--passthrough` uses PulseAudio (PipeWire's PulseAudio server is fine)
unless `--ao` names another output. Fast forward/rewind keeps AC-3 and
E-AC-3 outputs open with silence; with a DTS or TrueHD track the output is
closed and reopened, which can stall on PipeWire. A new stream starts on
VDR's audio track, and mpv keeps its output across a stream that is
replaced before it has data. If a passthrough output still stands after a
channel or recording change (PipeWire), suspending the sink
for a moment starts it again: `pactl suspend-sink SINK 1`, then
`pactl suspend-sink SINK 0`.

## Building

The release is in `VERSION`, shared by CMake and the plugin's Makefile;
releases are tagged `vX.Y.Z` (`CHANGELOG.md`). `vdr-mpvfe --version` adds
the git commit (`git describe`, taken when CMake configures).

### Client

Requirements: a C++17 compiler, CMake ≥ 3.16, libmpv with client API ≥ 2.2.

```bash
# Debian/Ubuntu
sudo apt install build-essential cmake ninja-build pkg-config libmpv-dev
# Windows: MSYS2 UCRT64 shell
pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,mpv}
# macOS: Homebrew
brew install cmake ninja pkgconf mpv

cmake -S . -B build -G Ninja && cmake --build build
sudo cmake --install build                 # /usr/local/bin/vdr-mpvfe
```

CI builds a Windows package (executable plus DLLs) and a macOS arm64
package (executable plus dylibs) as artifacts; playback on a Mac (picture,
sound, OSD) was reported to work with `--vo=gpu-next`. CMake options: `VDRFE_BUILD_CLIENT` (OFF: the core and
its tests only, no libmpv), `VDRFE_BUILD_TESTS`, `VDRFE_SANITIZE`.

### Server plugin

On the VDR machine, against the VDR that runs there (Debian/Ubuntu: VDR
2.6 or later, from the distribution or vdr-portal):

```bash
# Debian package (needs vdr-dev, debhelper, cmake): ../vdr-plugin-mpvfe_*.deb
dpkg-buildpackage -b -us -uc
sudo apt install ../vdr-plugin-mpvfe_*.deb

# or with VDR's plugin Makefile (needs vdr-dev: vdr.pc and the headers)
make -C plugin && sudo make -C plugin install
```

The package depends on the exact VDR build it was made for, runs the unit
tests while it builds and is installed disabled; its `README.Debian` has
the commands that switch VDR from xineliboutput to it and back.

## Server setup

**xineliboutput:** nothing beyond what `vdr-sxfe` needs. In the plugin
setup, enable remote clients (port 37890) with the TCP transport, and list
the client's address in `plugins/xineliboutput/allowed_hosts.conf`.

**mpvfe plugin**, instead of xineliboutput (same port, so clients need no
change):

```bash
printf '[mpvfe]\n--primary\n--remote=37890\n' | sudo tee /etc/vdr/conf.d/50-mpvfe.conf
sudo mv /etc/vdr/conf.d/50-xineliboutput.conf /etc/vdr/conf.d/50-xineliboutput.conf.off
sudo systemctl restart vdr                 # by hand: vdr -P "mpvfe --primary --remote=37890"
```

Going back is the reverse: remove `50-mpvfe.conf`, rename
`50-xineliboutput.conf.off`, restart VDR. Allowed clients come from
`<VDR config>/plugins/mpvfe/allowed_hosts.conf` (Debian:
`/var/lib/vdr/plugins/mpvfe/`), else VDR's `svdrphosts.conf`;
xineliboutput's `allowed_hosts.conf` can be copied over. Keys keep their
`remote.conf` entries (the clients send the same key names).

| plugin option | |
|---|---|
| `-r`, `--remote=[ADDR:]PORT` | listen for clients (default 37890) |
| `-o`, `--osd=WxH` | OSD size (default 1280x720) |
| `-p`, `--pace=MS` | read-ahead limit in playing time, for clients that report their position (default 3000, 0: off) |
| `--primary` | primary device at startup |
| `--clock-client=ADDR[,ADDR...]` | with several clients, those at these addresses provide the replay position (default: the first that reports it) |
| `--no-discovery` | do not answer LAN discovery broadcasts |
| `--allowed-hosts=FILE` | hosts allowed to connect |

`svdrpsend PLUG mpvfe STAT` shows the stream, dropped data and the
clients. Design and measurements:
[docs/server-plugin.md](docs/server-plugin.md).

## Usage

```bash
vdr-mpvfe vdr.example.org          # or host:port, xvdr://host:port
vdr-mpvfe                          # search the server on the local network
vdr-mpvfe -f --keys=vdr vdrhost    # fullscreen, direct VDR keys
vdr-mpvfe -g960x540+1600+0 --no-border vdrhost   # placed, no title bar
```

`-g`, `-w`, `-h` and `-v` work as in vdr-sxfe. Other vdr-sxfe options are
not accepted; the video and audio output are mpv's (`--vo`, `--ao`).

| option | |
|---|---|
| `-f`, `--fullscreen` | start fullscreen |
| `-g`, `--geometry WxH[+X+Y]` | window size and position (mpv's `--geometry`: X style, `-X`/`-Y` from the right/bottom, or `X:Y`); without a size the window starts at 1280x720 |
| `-w`, `--width W`, `-h`, `--height H` | window size (override the size of `-g`) |
| `--no-border` | window without title bar and frame |
| `--title TEXT` | window title (default VDR) |
| `--hwdec MODE` | mpv hardware decoding (`auto-safe` default, `no`, `vaapi`, ...). If the hardware cannot decode a channel's format at all, `no` makes the channel start about a second earlier |
| `--vo`, `--ao` | mpv video / audio output (`mpv --vo=help`, `mpv --ao=help` list them); mpv's own choice if the named one fails |
| `--passthrough[=LIST]` | send Dolby / DTS undecoded to the audio output, for a receiver (vdr-sxfe: xine's `pulseaudio_a52_pass_through`). `LIST` of `ac3`, `eac3`, `dts`, `dts-hd`, `truehd`; alone: `ac3`. Uses PulseAudio unless `--ao` is given; pick the device with `-o audio-device=...` |
| `-k`, `--keys xkeysym\|vdr` | key mode (below) |
| `--no-hotkeys` | do not handle F11 / Esc / Ctrl+Q locally |
| `--no-reconnect` | exit when the connection is lost |
| `--no-server-ext` | do not use the extensions of the mpvfe server plugin |
| `-o`, `--mpv-option K=V` | any mpv option, e.g. `-o vo=gpu-next -o audio-device=...` |
| `--use-mpv-config` | read the user's `mpv.conf` |
| `-v` | more logging (`-vv`: protocol trace and mpv log) |
| `-H`, `--help`, `--version` | help, version |

Local hotkeys: **F11** or **double click** toggles fullscreen, **Esc** or
**Ctrl+Q** quits (Esc as in vdr-sxfe, so VDR's Back is usually on
Backspace). Everything else goes to VDR.

Window position: Wayland does not let programs place their windows, so
with a position in `-g` the window is opened through X11 (Xwayland). The
window manager can still move it: KDE keeps windows inside the screen, so
a negative offset that hid the title bar under vdr-sxfe has no effect
there; use `--no-border` instead.

### Keys

* `--keys=xkeysym` (default): keys are sent like `vdr-sxfe` does,
  `KEY XKeySym <keysym>`. If you used `vdr-sxfe`, your `remote.conf`
  already has the mapping; otherwise VDR starts key learning on first
  connection. Example `remote.conf` lines:

      XKeySym.Up         Up
      XKeySym.Return     Return
      XKeySym.m          m
      XKeySym.BackSpace  BackSpace

* `--keys=vdr`: VDR key names are sent directly, no `remote.conf` needed:

  | key | VDR | key | VDR |
  |---|---|---|---|
  | arrows | Up/Down/Left/Right | Enter | Ok |
  | Backspace (Esc with `--no-hotkeys`) | Back | m, Home | Menu |
  | F1–F4 | Red/Green/Yellow/Blue | 0–9 | 0–9 |
  | i, F5 | Info | Space | Play/Pause |
  | s | Stop | r | Record |
  | `.` / `,` | FastFwd / FastRew | PgUp / PgDn | Channel+ / Channel- |
  | p | PrevChannel | + / - | Volume+ / Volume- |
  | a | Audio | t | Subtitles |
  | e | Schedule | c | Channels |
  | w | Timers | l | Recordings |
  | o | Setup | k | Commands |

  Media keys (play, stop, volume, ...) map to their VDR counterparts.

## Architecture

```
 VDR server                               vdr-mpvfe client
┌──────────────────────────┐ control: text, OSD  ┌───────────────────────┐   ┌────────────────┐
│ VDR: live TV, replay     │───────────────────▶ │ Session (src/core)    │──▶│ OSD compositor │──▶ mpv overlay
│                          │ ◀─── KEY, CLOCK ─── │  flush/discard,       │   └────────────────┘
│ output plugin:           │                     │  trick play retiming, │
│  xineliboutput, or mpvfe │ data: TS or PES ──▶ │  sync, PAT/PMT, keys  │──▶ stream buffer ──▶ mpv
│  (plugin/: CLOCK, PACE)  │   TCP port 37890    └───────────────────────┘    (vdrfe:// stream: decode, display)
└──────────────────────────┘
```

* `src/core` — protocol logic without I/O: the session state machine
  (flush/discard, trick speed, sync replies, position), OSD decoders and
  compositor, PAT/PMT cache, trick play retiming, key mapping. Fully unit
  tested.
* `src/net` — sockets, the control and data connections, LAN discovery.
* `src/app` — the libmpv player and the program.
* `plugin/` — the mpvfe VDR output plugin: device, server (clients,
  queues) and `clock.cpp` (position and read-ahead, no VDR headers, unit
  tested with the client's tests); its OSD encoders come from `src/core`.
* `debian/` — the package of the plugin (the client is not packaged yet).
* `tools/` — debugging helpers.

The wire protocol is in [docs/protocol.md](docs/protocol.md). What the
server, the plugins and mpv really do, and how it was found, is in
[docs/lessons.md](docs/lessons.md): read it before changing the stream,
trick play, OSD or position code.

## Testing

```bash
ctest --test-dir build --output-on-failure      # unit + integration
cmake -S . -B build-asan -G Ninja -DVDRFE_SANITIZE=ON && cmake --build build-asan
```

* `unit` (`build/vdrfe_tests [filter]`) — the core and the plugin's
  clock: round trips of all OSD codecs, split-point and fuzz tests of the
  parsers, a PAT/PMT capture from a real VDR.
* `integration` — the client headless (`--vo=null --ao=null`) against
  `testbench/mockvdr.py`, a mock xineliboutput server that streams
  generated HD/SD test channels (the HD one with open GOPs like
  broadcasts), draws an OSD menu and reacts to keys. It checks the
  handshake, keys, video after channel switches, audio track following,
  OSD pixels, the menu after a reconnect, a server that vanishes (needs
  user namespaces, skipped without them); fast forward/rewind (pictures
  shown, the reported position follows them, replay resumes there, also
  when rewinding into the start while the last pictures trickle in); still
  pictures after jumps in a paused replay (keys 1/3) and Play from there;
  Play up to the last cut mark with VDR 2.8 polling, data behind the
  control lines and a 40 ms round trip; the mpvfe plugin's CLOCK
  extension (`--ext`); `--passthrough` (E-AC-3 as IEC 61937 bursts, kept
  open through trick play, no track switch when the next channel lists
  its Dolby track elsewhere, one output through Stop and a channel switch
  right after it); and on Xvfb that the mouse pointer hides in
  fullscreen. Needs Python 3, Pillow and ffmpeg; Xvfb for the pointer
  check (skipped without it).
* real VDR in a container (podman or docker; not part of `ctest`):
  `testbench/vdr/run.sh 2.6` (Debian's VDR 2.6.9) or `2.8` (VDR 2.8 from
  apt.vdr-portal.de), optionally with check names; `VDRFE_PLUGIN=mpvfe`
  runs the same checks against this repository's plugin. CI runs both
  plugins on both versions; the xineliboutput jobs report but do not fail
  the run (their timing checks are flaky on CI runners). It builds a container with VDR, generates test
  recordings, starts VDR headless and runs `testbench/run_vdr_tests.py`:
  replay from SVDRP `PLAY`, the picture in real time, VDR's progress
  display against the picture, where Play resumes after pause and trick
  play, how far VDR reads ahead in a radio replay, live TV through the
  iptv plugin (channel switches, joining a running channel), cutting marks
  (key 9 and Play with "Pause at last mark"), still pictures after a skip
  while paused, jumps, cuts ("Skip edited parts"), an old PES recording (`ts2pes.py`), fast forward
  through pictures in two PES (`split_slices.py`, as interlaced HD in
  fields), a client joining a paused replay, the OSD of a client
  connecting while a menu is open, `--clock-client`, connections that are
  reset, say nothing or send keys under ever new remote names, and vdr-fbfe
  (headless, vdr-sxfe's protocol code) alone and next to vdr-mpvfe.
  `soak` (only when named, `VDRFE_SOAK_MIN`, default 10) zaps, replays and
  opens menus with two clients and checks that they stay connected and
  that memory stays flat. Server-side problems are reported as known
  failures (`VDRFE_STRICT=1` makes them fail); a failed run keeps the
  client logs in `build-vdrfe-vdrXX/logs/`.

The mock server is also handy for development without a VDR:

```bash
testbench/gen_media.sh /tmp/media
testbench/mockvdr.py /tmp/media/hd.ts /tmp/media/sd.ts --port 37890
build/vdr-mpvfe 127.0.0.1   # m = menu, PgUp/PgDn = channels, p = pause,
                            # media keys = fast forward/rewind/play
```

Test aids in the client: `--osd-dump DIR` writes every composed OSD as PPM,
`--script-keys "m,DOWN,sleep:500,ENTER"` presses keys,
`--screenshot SECONDS:FILE` saves a window screenshot (video + OSD),
`--stream-dump DIR` writes the stream as handed to mpv (one file per flush),
`--exit-after SECONDS`.

## License

GPL-2.0-or-later. The OSD bitmap formats and the protocol follow
vdr-plugin-xineliboutput (© Petri Hintukainen, GPL-2.0-or-later); the
implementation here is independent.
