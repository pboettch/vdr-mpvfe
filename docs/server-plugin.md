# Design sketch: a server plugin for remote frontends

Status: proposal, nothing implemented. Written 2026-12-20 after the VDR 2.8
mark jump problems (lessons.md). It describes a new VDR output plugin for
remote frontends such as vdr-mpvfe, compatible with the xineliboutput
protocol, and how to get there.

## Why

vdr-mpvfe works around server-side design limits that no client can remove
(details and measurements in [lessons.md](lessons.md)):

| Problem | Where it comes from |
|---|---|
| VDR asks for the position (`GetSTC`) on every frame before the last cut mark (2.8); over a slow link every request is a network round trip, and replay crawls | VDR asks; the plugin forwards each request to the network |
| A stale position answers a request made after a flush (black screen at the last mark) | `GETSTC` has no request id: the plugin takes the first `STC` line that arrives |
| Progress display runs ahead after jumps | VDR's `cPtsIndex` holds 1024 frames; the plugin lets VDR read ahead as far as TCP backpressure allows (2 MB queue + sockets + client buffer) |
| `GetSTC` timeout gives VDR -1 (PTS 0xFFFFFFFF): a jump to the first or last frame sent | plugin |
| Several frontends: the first answer wins, also from a frontend that shows nothing useful | plugin |
| Data arrives 25-40 ms after the control lines; the first frame after a flush is held back | plugin (own writer queue, two connections) |
| `Flush()` is deprecated in VDR 2.8.4 (`Drain()` / `DrainDevice()`) | plugin not updated |

xineliboutput is a large plugin (local xine frontend, media player, DVD,
picture-in-picture, UDP/RTP/multicast, HTTP/RTSP, image viewer, many setup
menus) and its last release is 2.3.0. A remote-only plugin with a smaller
scope can fix the points above where they come from.

VDR itself could help with two 2.8 changes (the per-frame `GetSTC` before
the last mark, and the `EndPts` check right after `Empty()` with a position
from before the flush). Worth reporting as 2.8 regressions for devices
whose position costs time, but this design must not depend on them.

## Model

The plugin is a VDR **output device** (`cDevice`, primary device): VDR's
players feed it, VDR's OSD, menus and keys work unchanged, the frontend
shows what it gets. That is the point of vdr-mpvfe and is kept. The other
model, where the client plays recordings itself (streaming servers for
media-center clients), loses VDR's OSD and replay control and is out of
scope.

## Scope

In:

* remote frontends over TCP, one or several at once
* live TV, replay of TS and old PES recordings, trick play (fast
  forward/rewind, slow motion), still pictures, jumps, cutting marks
* audio track selection, Dolby passthrough (the client decides)
* OSD: palette and true-color skins (as today: RLE/HDMV, ARGB)
* keys from the frontend (`cRemote`), as xineliboutput's `XKeySym` and
  direct key names
* discovery on the LAN, `allowed_hosts.conf`-style access control
* VDR 2.6 and 2.8

Out: local output, media player (`PLAYFILE`), DVD, picture-in-picture,
UDP/RTP/multicast, HTTP/RTSP, image viewer, equalizer and post-processing
settings, screenshots (`GRAB`) at first.

## Compatibility

The plugin speaks the xineliboutput protocol as described in
[protocol.md](protocol.md), so vdr-sxfe, vdr-fbfe and vdr-mpvfe connect
unchanged and behave as with xineliboutput. Improvements are extensions a
client asks for in the handshake; a client that does not ask gets the old
behaviour.

Handshake (to be checked: how xineliboutput 2.3.0 treats an unknown line,
so the same client also works against the old plugin):

    C: CONTROL
    S: VDR-2.8.4 <plugin>-<version> OSDSTREAM READY EXT
    S: CLIENT-ID 2
    C: EXT CLOCK GEN PACE          (only if the greeting has EXT)
    S: EXT CLOCK GEN PACE          (what the server enables)

## Extensions

### CLOCK: answer `GetSTC` on the server

The client reports what it shows instead of being asked:

    C: CLOCK <gen> <pts> <speed> <age-us>

`pts` is the PTS of the picture on screen (33 bit), `speed` the playback
speed (1, 0 when paused or frozen, the trick factor), `age-us` how long ago
that was true when the line was sent. Sent when something changes (first
picture of a stream, pause, speed) and otherwise every ~200 ms.

`GetSTC()` then never touches the network: it returns the last report of
the current generation extrapolated by `speed` and the time since it
arrived (corrected by `age-us` and half the measured round trip). VDR's
per-frame polling costs nothing at any link speed, and a slow or lost line
only makes the value a little older, never -1.

Before the first picture of a generation (see GEN) the server answers from
what it knows: the PTS of the first frame it handed out since the flush,
minus one frame. No client-side guessing of margins.

Accuracy needed: VDR uses the value to resume after trick play, to save
the resume point, for the progress display, and in 2.8 to pause at the
last mark. Extrapolating at speed 1 for 200 ms is within a frame or two;
during trick play the client reports every picture.

### GEN: number every flush

Each flush (`DISCARD`, `Clear()`, `StillPicture()`, trick speed change)
gets a generation number, sent with the flush on the control channel and
in-band on the data channel. Every client report (`CLOCK`, flush
acknowledgements, buffer state) carries the generation it belongs to; the
server drops reports of older generations. Stale positions after a flush
are then impossible, whatever the latency, and the client needs no hold
after keys and no waiting for data.

### PACE: limit read-ahead by playing time

`Poll()` decides how far VDR may read ahead. xineliboutput only checks its
writer queues (bytes), so VDR hands out as much as the queues and sockets
take: more than 1024 frames of a low-bitrate recording, and seconds of
data between a jump and its first picture.

With PACE, `Poll()` returns "not ready" when the PTS of the last frame
handed out is more than `pace` seconds (default 3, setting) ahead of the
client's extrapolated position, or the byte queue is full. Effects:

* VDR's `cPtsIndex` always covers the picture on screen: correct progress
  display, resume and jumps.
* Less data to throw away on every jump and trick mode change.
* The client buffer can stay as it is; it no longer decides how far VDR
  reads ahead.

Live TV is not paced (the broadcast is real time). Trick play is paced by
pictures: at most a few I-frames ahead of the one on screen, which is what
the client displays anyway.

With several clients the slowest one paces (as TCP backpressure does
today).

### Order of control and data

Kept as two TCP connections: a data backlog would otherwise delay OSD
lines. With GEN the client no longer depends on the order between the two
(it applies a flush when it sees its generation on either connection, as
it does with `DISCARD` today). The plugin's writer must not hold the first
frame after a flush back until the next one arrives.

## Device behaviour

How the `cDevice` calls map (VDR 2.8.4 `device.h`):

| Call | Behaviour |
|---|---|
| `SetPlayMode` | `LIVE 0/1` to clients; pacing off for live TV |
| `ChannelSwitch` (status) | never drop the cached PAT/PMT or queued data for `n != 0`: with VDR 2.8 the new transfer is attached, and its PAT/PMT sent once, before the status message (2.6: after it); both orders must work. Stopping on `ChannelSwitch(0)` and `Clear` via `SetPlayMode` both come before the new PAT/PMT |
| `PlayTs` / `PlayPes` | queue the data for every client (stream position, generation); remember the PTS of each frame handed out (for PACE and for the answer before the first picture); keep the current PAT/PMT and send it to clients that connect mid-stream and after every flush |
| `Poll` | PACE (above); without PACE clients: free queue space, as xineliboutput |
| `Clear` | new generation, `DISCARD` |
| `Play` / `Freeze` | `TRICKSPEED 1` / `TRICKSPEED 0`; the clock speed follows |
| `TrickSpeed(speed, forward)` | as xineliboutput (`TRICKSPEED n [Backwards]`, I-frame mode), new generation |
| `StillPicture` | as xineliboutput's sequence (protocol.md), new generation; `GetSTC` returns the still's PTS once shown |
| `GetSTC` | CLOCK clients: local extrapolation from the primary client's reports; others: request with timeout as today, but the last good value instead of -1 on timeout |
| `DrainDevice` (2.8) / `Flush` (2.6) | ask the clients to play out; true once the primary client reports its buffers empty and the clock has passed the last frame sent |
| `SetAudioTrackDevice`, `SetDigitalAudioDevice`, `SetVolumeDevice`, `SetAudioChannelDevice` | forwarded as today |
| `GetOsdSize`, `GetVideoSize` | from the client's reported window/video size (as xineliboutput) |
| `GrabImage` | not supported at first |
| `cOsdProvider` | true-color OSD, sent as ARGB RLE (or HDMV for palette skins) with dirty rectangles |
| keys | `KEY` lines into `cRemote`, both key name schemes |

**Primary client.** With several clients one of them provides the clock:
the one configured as primary, else the first connected that has shown a
picture. The others are fed the same stream and are paced, but their
positions do not decide what VDR does. This removes the "first answer
wins" behaviour (a frontend on the VDR machine itself shifting resume
points).

## Client side (vdr-mpvfe)

* Negotiate `EXT`; with CLOCK, stop answering `GETSTC` from position
  guesses and send `CLOCK` reports instead; keep the current behaviour
  (answers, pushes, margins, hold after keys) for the old plugin.
* Session state already tracks generations per flush; the reports carry
  them.
* The mock (`testbench/mockvdr.py`) learns the extensions, so the client
  side is tested both ways.

## Testing

* **Unit tests** of the plugin logic without VDR: clock extrapolation,
  generation filtering, pacing decisions, OSD encoding. The core is kept
  free of VDR headers where possible, like vdr-mpvfe's `src/core`.
* **Against a real VDR, automated**: exists for xineliboutput
  (`testbench/vdr/run.sh 2.6|2.8`, also in GitHub CI): VDR runs headless in
  a container with the plugin as the only (primary) device, no DVB
  hardware, and generated recordings (SD MPEG-2 and H.264 720p50, open
  GOPs and B-frames, cutting marks). vdr-mpvfe headless connects; SVDRP
  (`PLAY`, `HITK`, `LSTR`) drives it; `testbench/run_vdr_tests.py` checks
  the picture and VDR's progress display (OSD dumps). Its known failures
  (progress ahead, the 1024-frame limit) are what the new plugin must
  turn into passes. Still to add: the checks of `run_integration.py`
  (trick play, jumps, still pictures, pause at the last mark), an old PES
  recording, the slow-link proxy, and live TV from a looped TS (to cover
  the 2.8 PAT/PMT loss).
* **Compatibility**: the same scenarios with vdr-sxfe headless and with
  vdr-mpvfe without extensions.
* Measured against the old plugin as the baseline: replay speed before the
  last mark over 40 ms, time from Play at a mark to the first picture,
  progress display error after a jump.

## Getting there

Decided (2026-12-20): a new plugin, no fork, in a `plugin/` directory of
this repository; the real-VDR test bench comes first and is in place.

1. **Replay core with CLOCK and PACE**: device, stream to clients, keys,
   OSD; measured with the real-VDR test bench against xineliboutput.
2. **GEN, primary client, `DrainDevice`**, live TV (PAT/PMT kept).
3. **Report the two 2.8 issues to VDR** independently.

## Open questions

* Name.
* License: GPL-2.0-or-later like VDR, xineliboutput and vdr-mpvfe, so
  xineliboutput code can be reused with its copyright notices.
* How xineliboutput 2.3.0 reacts to an unknown control line (`EXT`), so
  one client binary works with both plugins.
* Subtitles: VDR renders DVB subtitles into the OSD; teletext subtitles and
  `PlayTsSubtitle` need checking.
* Radio and audio-only recordings: the clock without video (audio PTS).
* UHD/HEVC bitrates: pacing by time keeps the byte queue large enough?
* Whether VDR's `cPtsIndex` limit also bites a well-paced device at 50 fps
  with long trick play runs.
