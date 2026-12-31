# vdr-mpvfe

Remote frontend for [vdr-plugin-xineliboutput](https://sourceforge.net/projects/xineliboutput/)
built on libmpv: a replacement for `vdr-sxfe` that keeps VDR's keyboard control and OSD and
needs no change on the server. Meant for public release (GPL-2.0-or-later, SPDX header in every
source file), so nothing private goes into tracked files.

Read [docs/lessons.md](docs/lessons.md) before changing the stream, trick play, OSD or position
(GETSTC) code: it holds what the real VDR, the plugin and mpv do, which the code alone does not
show. The wire protocol is in [docs/protocol.md](docs/protocol.md). Machine specific notes (test
server, what may be done on it) are in `CLAUDE.local.md`, which git ignores; read it before any
test against a real VDR.

## Layout

- `src/core` — protocol logic without I/O: session state machine (flush/discard, trick speed,
  sync replies, STC), OSD decoders and compositor, PAT/PMT cache, trick play retiming
  (`TsRetimer`), H.264 renumbering (`H264Renumber`), silent passthrough audio for trick play
  (`SilentAudio`), key mapping. Fully unit tested.
- `src/net` — sockets, control/data connections, LAN discovery.
- `src/app` — libmpv player (`MpvPlayer`, stream callback `vdrfe://<generation>`), options, main.
- `plugin/` — the mpvfe VDR server plugin (replaces xineliboutput's server side; design,
  extensions CLOCK/PACE and measurements in `docs/server-plugin.md`). VDR template Makefile,
  built and tested in the container (`VDRFE_PLUGIN=mpvfe testbench/vdr/run.sh 2.8`).
  `plugin/clock.cpp` has no VDR headers and is unit tested with the client's tests; the
  OSD encoders come from `src/core`.
- `tests/` — unit tests (`minitest.h`, `build/vdrfe_tests [filter]`).
- `testbench/` — `mockvdr.py` (mock xineliboutput server), `run_integration.py` (end-to-end test
  of the headless client against it), `gen_media.sh` (test channels), `run_vdr_tests.py`
  (headless client against a real VDR, in the container).
- `testbench/vdr/` — container with a real VDR (2.6.9 or 2.8) and the xineliboutput server:
  `Containerfile`, `run.sh` (host entry point), `make_recordings.sh`, `start_vdr.sh`, `svdrp.py`,
  `livetv.sh` (live TV: the iptv plugin plays the SD/HD recordings as channels 2 and 3),
  `ts2pes.py` (the SD recording as a PES recording of VDR before 1.7), `split_slices.py`
  (the FIELDS recording: every picture in two PES, as interlaced HD coded in fields).
  vdr-fbfe (headless `--video=none`) stands in for vdr-sxfe.
- `tools/` — debugging helpers (see below).
- `VERSION` — the release, read by CMake and `plugin/Makefile`; `CHANGELOG.md` per release
  (tags `vX.Y.Z`). A release also gets a `debian/changelog` entry (`X.Y.Z-1`).
- `debian/` — Debian package `vdr-plugin-mpvfe` only (the client is not packaged yet;
  installed disabled, see `README.Debian`): `dpkg-buildpackage -b -us -uc` on a machine
  with `vdr-dev` of the target VDR (the package depends on that VDR's `vdr-abi-*`). The
  build runs the unit tests (CMake without the client).

## Build and test

```sh
cmake -S . -B build -G Ninja && cmake --build build
ctest --test-dir build --output-on-failure          # unit + integration
cmake -S . -B build-asan -G Ninja -DVDRFE_SANITIZE=ON && cmake --build build-asan
./build-asan/vdrfe_tests
ASAN_OPTIONS=detect_leaks=0 python3 -I testbench/run_integration.py build-asan/vdr-mpvfe build/testmedia
```

The integration test needs Python 3, Pillow and ffmpeg. It regenerates `build/testmedia` when
`gen_media.sh` changes (stamp file). `VDRFE_ARGS="--hwdec=no"` passes extra client options. Run
it a few times after timing related changes: it measures positions with about 1 s of margin.

Real VDR in a container (podman or docker, a few minutes the first time):
`testbench/vdr/run.sh 2.8` and `testbench/vdr/run.sh 2.6`, optionally with check names.
Known server-side failures are listed per plugin in `KNOWN_BY_PLUGIN` of `run_vdr_tests.py`;
a check that starts to pass says so, then remove it there. Run it after stream, position or
OSD changes, with both plugins (`VDRFE_PLUGIN=mpvfe`) after plugin or `CLOCK` changes.

Before calling work done: unit tests, integration test and the sanitizer build all pass.

## Rules for changes

- A behaviour fix comes with a test that fails without it. For stream, trick play, OSD or
  position behaviour that is usually the mock + `run_integration.py`, not only a unit test.
  Check the failure for real (revert the fix or switch it off, run, restore).
- The mock must behave like the real server where the client depends on it (flush before
  TRICKSPEED, trick play starting and resuming at the frame nearest to the client's STC, the
  position polls after Play, ...). When the real VDR shows something the mock does not, change
  the mock first, then the client.
- Per-stream mpv settings go into the `loadfile` file-local options in
  `MpvPlayer::restart_stream`, never runtime property changes on a playing stream (see lessons).
- New protocol knowledge goes into `docs/protocol.md`; findings about VDR, the plugin, mpv or
  ffmpeg, and testing lessons, go into `docs/lessons.md`. That file is the project's memory:
  update it in the same change.
- The README "Known limitations" and feature list must match what was measured.
- Windows: the code and CI job are kept compiling, but Windows is low priority.
- Never commit captures of TV broadcasts (`--stream-dump` files, screenshots): copyrighted.
  Keep them in a temporary directory.
- Commit messages say what changed and why; end them with the `Co-Authored-By` trailer when
  Claude wrote the change.

## Debugging aids

- `-v` debug (also the heap in use every 60 s), `-vv` protocol trace and mpv log, including `trick picture N: pts orig -> fake` lines and
  every `GETSTC`/`STC`.
- `--vo=null --ao=null` headless, `--exit-after S`, `--script-keys "sleep:1500,m,DOWN,ENTER"`,
  `--keys=vdr` (VDR key names: FORWARD -> FastFwd, PLAY, STOP, digits, ...).
- `--osd-dump DIR` writes every composed OSD as PPM; `--stream-dump DIR` writes the stream as
  handed to mpv, one `gen-N.ts` per flush (after retiming).
- `VDRFE_PLUGIN_ARGS=--pace=0` passes options to the mpvfe plugin in the container;
  `PLUG mpvfe STAT` (SVDRP) shows bytes handed out, dropped data and the clients.
- A failed `testbench/vdr/run.sh` keeps the client log of every check in
  `build-vdrfe-vdrXX/logs/`; CI uploads them as the artifact `vdr-logs-<vdr>-<plugin>`.
- SVDRP (port 6419) to drive and check the server: `PLAY <n> [hh:mm:ss|begin]`, `CHAN`, `LSTR`,
  `LSTR <n>` (info, `X 1` = MPEG-2, `X 5` = H.264), `LSTT`, `HITK <key>`.
- `tools/vdr_ptsindex.py` (run on the VDR machine, read-only) lists the keyframes of a recording
  with the PTS VDR stores for them; `tools/retime_file.cpp` (target `vdrfe_retime_file`) runs
  `TsRetimer` offline over an I-frame trick play stream that still has its original timestamps.
- VDR 2.6.9 / plugin sources are worth reading for server behaviour: `dvbplayer.c`
  (`cPtsIndex`, `Empty`, `Action`), xineliboutput `frontend_svr.c`, `device.c`. VDR 2.8
  changed `dvbplayer.c` (per-frame GETSTC before the last mark); sources.debian.org has it.
- Mock options for server behaviour: `--rtt-ms 40` (slow link), `--last-mark S` (VDR 2.8
  "Pause at last mark" polling), `--ext` (the mpvfe plugin: CLOCK reports instead of
  GETSTC, positions answered as `plugin/clock.cpp` does).
