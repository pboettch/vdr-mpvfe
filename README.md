# vdr-mpvfe

A modern remote frontend for [VDR](https://www.tvdr.de/) with
[vdr-plugin-xineliboutput](https://sourceforge.net/projects/xineliboutput/),
built on [libmpv](https://mpv.io/). It replaces `vdr-sxfe` without any change
on the server: it shows the TV picture **and VDR's own OSD** (menus, skins,
replay display, subtitles) and sends the keyboard to VDR, so VDR is
controlled exactly as with `vdr-sxfe`.

Why: `vdr-sxfe` depends on xine-lib, which is barely maintained. mpv brings
current hardware decoding (VA-API, VDPAU, NVDEC, D3D11), good
deinterlacing, Wayland, X11 and Windows support.

## Status

Works against VDR 2.6 and 2.8 / xineliboutput 2.3 (TCP transport):

* live TV and replay, H.264/HEVC/MPEG-2 video, AC-3/E-AC-3/AAC/MP2 audio
* VDR OSD (palette and true-color skins) scaled to the window, blended over
  the video
* keyboard: vdr-sxfe compatible (`XKeySym` remote, existing `remote.conf`
  entries keep working) or direct VDR key names
* pause/play, fast forward and fast rewind with picture (keyframe trick
  play), audio track changes, channel switching (~0.2 s plus the wait for
  the next keyframe)
* live TV and recordings in H.264 and MPEG-2, including recordings from
  VDR before 1.7 (PES format)
* Dolby Digital passthrough to a receiver (`--passthrough`, S/PDIF or HDMI),
  through PulseAudio; measured with AC-3 over HDMI on PipeWire 1.4 / mpv
  0.40, including pause, fast forward/rewind (silent frames keep the
  output open, as xine did) and jumps
* automatic reconnect, server discovery on the LAN
* slow links (VPN, DSL): VDR's position requests are answered ahead of
  time, so replay should not stall where VDR 2.8 asks once per frame
  (before the last cut mark with "Pause at last mark" or "Skip edited
  parts"); tested against the mock's model of VDR 2.8 over a slow link.
  On a LAN, VDR 2.8.4 asked 450-1000 times a second there and replay ran
  at normal speed after the first picture stood for about 2 s
* VDR 2.8 jump to the last cut mark (key 9) and Play with "Pause at last
  mark" or "Skip edited parts": plays up to the mark and pauses there
  (with earlier versions the picture stayed black until a second Play)
  Against a real VDR 2.6.9 with answers delayed 40 ms, VDR got its
  position ~500 times a second instead of 23
* Linux (Wayland, X11) and Windows builds

Not yet supported:

* the xineliboutput media player (`PLAYFILE`: playing files/DVDs through
  the server), picture-in-picture, screenshots for VDR (`GRAB`)
* UDP/RTP transports (TCP only)
* a still picture for a frontend that connects to a paused replay: VDR
  sends nothing while paused, so it shows the OSD only; after Play
  replay goes on about 4 s after the paused picture (the mpvfe plugin;
  measured with VDR 2.8.4)

Several frontends at once: xineliboutput asks every connected frontend
for the playback position (`GETSTC`) and uses the first answer. VDR
continues replay after fast forward/rewind, and saves the resume point,
at that position, so it follows whichever frontend answers fastest (one
on the VDR machine itself always wins). With `vdr-sxfe` there, replay
resumed up to ~25 s away from the picture shown, or where trick play
started; with vdr-mpvfe as the only frontend it resumes within a second.

A frontend that connects (or reconnects) while a true-color OSD is open
shows only what VDR redraws next, not the whole menu: xineliboutput does
not re-send it, vdr-sxfe has the same problem. With the mpvfe server plugin
the whole menu appears.

Skipping back with 1 (or Green) during replay was reported to jump forward
at times on a real VDR (2.6.9, an H.264 recording); not reproduced yet.

Fast rewind into the start of an HD recording: VDR sends the last pictures
it has buffered very slowly once it reaches the start, so replay continues
after about 4.5 s from the earliest picture it has sent, which can be ~20 s
into the recording, not from the very beginning.

VDR's replay progress display runs ahead of the picture when more than
1024 frames sit between VDR and the screen (VDR forgets older ones): 13 MB
of an SD MPEG-2 recording. On a LAN about 11.5 MB are in flight; a link
that buffers a few MB more (seen with a test proxy) makes it race after
every jump. VDR 2.8 with "Pause at last mark": Play from the last cut mark
takes about 2 s on a LAN (5 s over 40 ms round trip) until the picture
there is shown, as VDR sends little while it polls on every frame.

Passthrough: list only codecs the audio output takes. When it refuses one
(an E-AC-3 track on an output that only takes AC-3), mpv switches to
decoding but playback then stops. PulseAudio shows what an output takes:
`pactl list sinks`, "Formats". mpv's own PipeWire output stalls with
passthrough, so `--passthrough` uses PulseAudio (PipeWire's PulseAudio
server is fine) unless `--ao` names another output. Fast forward/rewind
keeps AC-3 and E-AC-3 outputs open with silence; with a DTS or TrueHD
track the output is closed and reopened, which can stall on PipeWire.

## Building

Requirements: a C++17 compiler, CMake ≥ 3.16, libmpv ≥ 0.33 (client API 2.2).

Debian/Ubuntu:

```bash
sudo apt install build-essential cmake pkg-config libmpv-dev
cmake -S . -B build
cmake --build build
```

Windows (MSYS2 UCRT64 shell):

```bash
pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,mpv}
cmake -S . -B build -G Ninja
cmake --build build
```

macOS (Homebrew):

```bash
brew install cmake pkgconf mpv
cmake -S . -B build
cmake --build build
```

CI builds a Windows package (executable plus DLLs) and a macOS arm64
package (executable plus dylibs) as artifacts. The macOS build is compiled
and unit tested by CI only; playback on a Mac has not been tested yet.

## Installing

The client is one executable:

```bash
sudo cmake --install build                 # /usr/local/bin/vdr-mpvfe
```

`vdr-mpvfe --version` names the release and, for builds from git, the
commit (`git describe`, taken when CMake configures). The version is in the
file `VERSION`, shared with the server plugin; releases are tagged
`vX.Y.Z`.

On the VDR server nothing has to change: vdr-mpvfe talks to the stock
xineliboutput plugin. The [mpvfe server plugin](#mpvfe-server-plugin-experimental)
is optional. On Debian/Ubuntu (VDR 2.6 or later, packages from the
distribution or vdr-portal) it can be packaged: on the VDR machine, with
`vdr-dev`, `debhelper` and `cmake` installed,

```bash
dpkg-buildpackage -b -us -uc               # ../vdr-plugin-mpvfe_*.deb
sudo apt install ../vdr-plugin-mpvfe_*.deb
```

The package depends on the exact VDR build it was made for and is
installed disabled; its `README.Debian` has the commands that switch VDR
from xineliboutput to it and back. Without the package:

```bash
sudo apt install vdr-dev                   # vdr.pc and the headers
make -C plugin && sudo make -C plugin install
# options as xineliboutput's: same port, so clients need no change
printf '[mpvfe]\n--primary\n--remote=37890\n' | sudo tee /etc/vdr/conf.d/50-mpvfe.conf
sudo mv /etc/vdr/conf.d/50-xineliboutput.conf /etc/vdr/conf.d/50-xineliboutput.conf.off
sudo systemctl restart vdr
```

Allowed clients come from `<VDR config>/plugins/mpvfe/allowed_hosts.conf`
(Debian: `/var/lib/vdr/plugins/mpvfe/`), else VDR's `svdrphosts.conf`;
xineliboutput's `allowed_hosts.conf` can be copied over. Keys keep their
`remote.conf` entries (the clients send the same key names). Not taken
over: xineliboutput's local frontend (`--local`), UDP/RTP transport, the
media player (`PLAYFILE`). Going back is the reverse: remove
`50-mpvfe.conf`, rename `50-xineliboutput.conf.off`, restart VDR.
`svdrpsend PLUG mpvfe STAT` shows the connected clients.

## Usage

```bash
vdr-mpvfe vdr.example.org          # or host:port, xvdr://host:port
vdr-mpvfe                          # search the server on the local network
vdr-mpvfe -f --keys=vdr vdrhost    # fullscreen, direct VDR keys
vdr-mpvfe -g960x540+1600+0 --no-border vdrhost   # placed, no title bar
```

`-g`, `-w`, `-h` and `-v` work as in vdr-sxfe. Other vdr-sxfe options are
not accepted; the video and audio output are mpv's (`--vo`, `--ao`).

Options (see `--help`):

| option | |
|---|---|
| `-f`, `--fullscreen` | start fullscreen |
| `-g`, `--geometry WxH[+X+Y]` | window size and position (mpv's `--geometry`: X style, `-X`/`-Y` from the right/bottom, or `X:Y`); without a size the window starts at 1280x720 |
| `-w`, `--width W`, `-h`, `--height H` | window size (override the size of `-g`) |
| `--no-border` | window without title bar and frame |
| `--hwdec MODE` | mpv hardware decoding (`auto-safe` default, `no`, `vaapi`, ...) |
| `--vo`, `--ao` | mpv video / audio output (`mpv --vo=help`, `mpv --ao=help` list them); mpv's own choice if the named one fails |
| `--passthrough[=LIST]` | send Dolby / DTS undecoded to the audio output, for a receiver (vdr-sxfe: xine's `pulseaudio_a52_pass_through`). `LIST` of `ac3`, `eac3`, `dts`, `dts-hd`, `truehd`; alone: `ac3`. Uses PulseAudio unless `--ao` is given; pick the device with `-o audio-device=...` |
| `-k`, `--keys xkeysym\|vdr` | key mode (below) |
| `--no-hotkeys` | do not handle F11 / Esc / Ctrl+Q locally |
| `--no-reconnect` | exit when the connection is lost |
| `--no-server-ext` | do not use the extensions of the mpvfe server plugin |
| `-o`, `--mpv-option K=V` | any mpv option, e.g. `-o vo=gpu-next -o audio-device=...` |
| `--use-mpv-config` | read the user's `mpv.conf` |
| `-v` | more logging (`-vv`: protocol trace and mpv log; more `v`s add nothing) |
| `-H`, `--help`, `--version` | help, version |

Local hotkeys: **F11** or **double click** toggles fullscreen, **Esc** or
**Ctrl+Q** quits (Esc as in vdr-sxfe, so VDR's Back is usually on
Backspace). Everything else goes to VDR.

Window position: Wayland does not let programs place their windows, so
with a position in `-g` the window is opened through X11 (Xwayland).
The window manager can still move it: KDE keeps windows inside the
screen, so a negative offset that hid the title bar under vdr-sxfe has no
effect there; use `--no-border` instead.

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

## Server setup

Nothing beyond what `vdr-sxfe` needs: in the xineliboutput plugin setup,
enable remote clients (port 37890) with the TCP transport, and list the
client's address in `plugins/xineliboutput/allowed_hosts.conf`.

A true-color skin can use 32-bit OSDs: vdr-mpvfe announces ARGB OSD support
to the server.

### mpvfe server plugin (experimental)

[`plugin/`](plugin) holds a new VDR output plugin, **mpvfe**, that replaces
xineliboutput's server side: same protocol and port, so vdr-sxfe and
vdr-mpvfe without extensions connect as before. With vdr-mpvfe the client
reports the picture it shows (`CLOCK`) and the plugin keeps VDR's
read-ahead to 3 s of playing time (`PACE`). Measured in the container test
bench (VDR 2.6.9 and 2.8.4, generated 2 min recordings): VDR's progress
display within 0.1 s of the picture (xineliboutput: 57 s ahead for SD at
1 Mbit/s, 4-6 s for HD), and Play after fast forward/rewind resumes on the
picture shown. Live TV (channel switches, a client joining a running
channel) shows the first picture within 0.2-1.4 s. xine frontends
(vdr-sxfe, checked with vdr-fbfe) work alone and next to vdr-mpvfe: they
get the timing master role as with xineliboutput, and a true color OSD
reduced to 256 colors if their video driver has no ARGB overlays. A
client that connects while a menu is open gets all of it. Cutting marks,
still pictures, jumps and PES recordings were checked as well. Design and plan: [docs/server-plugin.md](docs/server-plugin.md).

```bash
make -C plugin && sudo make -C plugin install   # needs vdr-dev (vdr.pc)
vdr -P "mpvfe --primary --remote=37890"   # instead of -P xineliboutput
```

Options: `-r/--remote=[ADDR:]PORT`, `-o/--osd=WxH` (default 1280x720),
`-p/--pace=MS` (0: off), `--primary`, `--no-discovery`,
`--clock-client=ADDR[,ADDR...]` (with several clients, the one at these
addresses provides the replay position; default: the first one),
`--allowed-hosts=FILE` (default VDR's `svdrphosts.conf`). `svdrpsend PLUG
mpvfe STAT` shows the stream, dropped data and the clients.

## How it works

```
             control (text + OSD) ┌──────────────┐  OSD   ┌───────────────┐
 VDR + xineliboutput ────────────▶│   Session    │───────▶│ OSD compositor │──▶ mpv overlay-add
  (port 37890)       ◀── KEY ─────│ (src/core)   │        └───────────────┘
                     data (TS) ──▶│ discard/flush│─TS──▶ stream buffer ──▶ mpv stream_cb ──▶ decode/display
                                  └──────────────┘
```

* `src/core` — protocol logic without I/O: OSD RLE decoders, parsers for
  both channels, the session state machine (flush/discard, trick speed,
  sync replies), PAT/PMT tracking, key mapping. Fully unit tested.
* `src/net` — sockets, connection threads, discovery.
* `src/app` — libmpv integration and the program.

The wire protocol is documented in [docs/protocol.md](docs/protocol.md).
What the server, the plugin and mpv really do (and how it was found) is in
[docs/lessons.md](docs/lessons.md); read it before changing the stream,
trick play or OSD code. `tools/` has debugging helpers for that.
[docs/server-plugin.md](docs/server-plugin.md) describes the server plugin
in `plugin/`, which removes server-side limits the client works around.

## Testing

```bash
cmake -S . -B build && cmake --build build
ctest --test-dir build --output-on-failure
```

* Against a real VDR (needs podman or docker; not part of `ctest`):
  `testbench/vdr/run.sh 2.6` (Debian's VDR 2.6.9) or `2.8` (VDR 2.8 from
  apt.vdr-portal.de) builds a container with VDR and the xineliboutput
  server plugin, generates test recordings, starts VDR headless and runs
  `testbench/run_vdr_tests.py`: replay from SVDRP `PLAY`, picture in real
  time, VDR's progress display against the picture, where Play resumes
  after pause, fast forward and fast rewind, how far VDR reads ahead
  in a radio replay, live TV through the iptv plugin (channel switches
  with SVDRP `CHAN`, joining a running channel), cutting marks (key 9 to
  the last mark and Play with "Pause at last mark"), still pictures after a
  skip while paused, jumps, an old PES recording (`ts2pes.py`), fast
  forward through pictures in two PES (as interlaced HD in fields), a
  client joining a paused replay, the OSD of
  a client connecting while a menu is open, `--clock-client`, and
  xineliboutput's vdr-fbfe (headless, vdr-sxfe's protocol code) alone and
  next to vdr-mpvfe. `soak` (only when named, `VDRFE_SOAK_MIN`, default
  10) zaps, replays and opens menus with two clients and checks that they
  stay connected and that memory stays flat. Server-side problems are
  reported as known failures (`VDRFE_STRICT=1` makes them fail).
  `VDRFE_PLUGIN=mpvfe` runs the same checks against this repository's
  server plugin. CI runs both plugins on both versions.
* `unit` — protocol core tests (`build/vdrfe_tests [filter]`), including
  round trips of all OSD codecs, split-point and fuzz tests of the parsers
  and a PAT/PMT capture from a real VDR.
* `integration` — runs the client headless (`--vo=null --ao=null`) against
  `testbench/mockvdr.py`, a mock xineliboutput server that streams
  generated HD/SD test channels, draws an OSD menu and reacts to keys. It
  checks handshake, keys, video after channel switches, audio track
  following, the OSD pixels, the menu after a reconnect, and fast
  forward/rewind: pictures are shown,
  the position reported to the server follows them and replay resumes
  there, also when rewinding into the start of the recording while the
  last pictures trickle in, and replay up to the last cut mark over a
  link with 40 ms round trip time (VDR 2.8 polling), and that
  `--passthrough` hands E-AC-3 to the audio output as IEC 61937 bursts
  and keeps that output open through fast forward/rewind, that jumps in
  a paused replay (keys 1/3) show VDR's still picture and Play continues
  from there, that Play after a jump to the last cut mark (key 9, VDR 2.8
  polling, data 40 ms behind the control lines, also over a 40 ms round
  trip with the progress display shown) shows a picture before VDR
  pauses at the mark, the same with the mpvfe plugin's CLOCK extension
  (no position requests, resume at the reported picture), and, on Xvfb,
  that the mouse pointer hides over the fullscreen window. The HD test
  channel uses open GOPs (non-IDR keyframes) like broadcasts. Needs Python 3, Pillow and ffmpeg; Xvfb
  for the pointer check (skipped without it).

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

Sanitizer build: `cmake -S . -B build-asan -DVDRFE_SANITIZE=ON`.

## License

GPL-2.0-or-later. The OSD bitmap formats and the protocol follow
vdr-plugin-xineliboutput (© Petri Hintukainen, GPL-2.0-or-later); the
implementation here is independent.
