# Design sketch: a server plugin for remote frontends

Status: milestone 1 implemented in [`plugin/`](../plugin) as **mpvfe**
(`-P mpvfe`), measured below. Written 2026-12-20 after the VDR 2.8 mark
jump problems (lessons.md). It describes a new VDR output plugin for remote
frontends such as vdr-mpvfe, compatible with the xineliboutput protocol, and
how to get there.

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

Measured with milestone 1: mpvfe needs neither VDR change. `GetSTC` is
answered from the client's reports without a round trip, so replay up to
the last mark over a 40 ms link runs at 97 % speed without a single
`GETSTC`, and reports from before a flush are dropped by their generation.
With xineliboutput the client has to push its position unasked while VDR
polls; with those pushes, a progress display request still in flight at a
key gets two answers, and the second one, carrying the old position, can
answer VDR's first request after the flush. VDR then pauses at the last
mark with nothing on screen (`mark jump (slow link)`, about one run in four
in the mock; lessons.md). Neither the pushes nor that race exist with mpvfe.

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
* keys from the frontend (`cRemote`, 16 names at most: VDR keeps each until
  it ends), as xineliboutput's `XKeySym` and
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

Handshake (the client sends `EXT` only when the greeting ends with it, so
xineliboutput never sees the line; vdr-sxfe checks for
`xineliboutput-2.3.0 ` in the greeting, which mpvfe keeps):

    C: CONTROL
    S: VDR-2.8.4 xineliboutput-2.3.0 mpvfe-0.1.0 OSDSTREAM READY EXT
    S: CLIENT-ID 2
    C: EXT CLOCK PACE              (only if the greeting ends with EXT)
    S: EXT CLOCK PACE              (what the server enables)

`vdr-mpvfe --no-server-ext` leaves the extensions off.

## Extensions

### CLOCK: answer `GetSTC` on the server

The client reports what it shows instead of being asked:

    C: CLOCK <gen> <pts> <speed> <age-us>

`gen` is the stream position of the last `DISCARD` (see GEN), `pts` the
PTS of the picture on screen (33 bit, the original one in trick play),
`speed` the playback speed in 1/1000 (1000 normal, 500 slow motion, 0 when
paused and in I-frame trick play; integers, so no locale trouble), `age-us`
how long ago that was true when the line was sent. Sent when something
changes (first picture of a stream, speed, every new picture in I-frame
trick play) and otherwise every 200 ms. A client that connects mid-stream
missed the last `DISCARD`: after `CONFIG END` the server sends
`CLOCKGEN <gen>`.

`GetSTC()` then never touches the network: it returns the last report of
the current generation extrapolated by `speed` and the time since it
arrived (corrected by `age-us` and half the measured round trip). VDR's
per-frame polling costs nothing at any link speed, and a slow or lost line
only makes the value a little older, never -1.

Before the first picture of a generation (see GEN) the server answers from
what it knows: the PTS of the first frame it handed out since the flush,
minus 2 s (the last cut mark can be a GOP before the I-frame shown there,
lessons.md), or that frame itself in I-frame trick play; with nothing
handed out yet, the last position minus 2 s. No client-side guessing of
margins. Only the primary client's reports count (the lowest client id
with CLOCK); without such a client `GetSTC` asks with `GETSTC` as
xineliboutput does, but keeps the last good value instead of -1 on a
timeout.

Accuracy needed: VDR uses the value to resume after trick play, to save
the resume point, for the progress display, and in 2.8 to pause at the
last mark. Extrapolating at speed 1 for 200 ms is within a frame or two;
during trick play the client reports every picture.

### GEN: number every flush

Not needed for milestone 1: the stream position each `DISCARD` carries
already names the generation, on both connections, and `CLOCK` uses it.
Flush acknowledgements and buffer state with generations remain to do.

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

With PACE, the device is "not ready" when the PTS of the last frame
handed out is more than `pace` seconds (default 3, `--pace=MS`) ahead of
the client's extrapolated position, or the byte queue is full. VDR's
replay calls `Poll()` only after the device refused data, so the play
functions (`PlayTs`, `PlayVideo`) refuse at the start of a video frame
while not ready, and `Poll()` waits until it is (as xineliboutput does with
its own queue). Effects:

* VDR's `cPtsIndex` always covers the picture on screen: correct progress
  display, resume and jumps.
* Less data to throw away on every jump and trick mode change.
* The client buffer can stay as it is; it no longer decides how far VDR
  reads ahead.

The PTS can jump without a flush: "Skip edited parts" goes from a cut to the
next begin mark within the stream, and recordings have reception gaps.
The clock keeps the frames handed out as stretches without a jump (a step
of more than 1 s) and adds up their lengths: the time between two
stretches is not playing time (bench checks `skip_edited_sd`,
`skip_edited_hd`).

Live TV is not paced (the broadcast is real time). Trick play is paced by
pictures: at most 8 I-frames ahead of the one on screen. 4 were too few:
mpv shows a trick picture only when about 3 more have arrived
(lessons.md), and a new stream needs some before its first picture; with
4 nothing was shown, the client ended its stream after 0.5 s without data,
and fast forward ran in bursts.

Measured with the real-VDR test bench (generated 2 min recordings, VDR
2.6.9 and 2.8.4, same client):

| check | xineliboutput | mpvfe |
|---|---|---|
| progress display, SD 1 Mbit/s | +57 s ahead | within 0.1 s |
| progress display, HD 4 Mbit/s | +4 to +6 s ahead | within 0.1 s |
| Pause, Play | resumes on the picture | resumes on the picture |
| FastFwd/FastRew, Play | far from the picture shown (check limited, see `KNOWN`) | resumes on the picture shown |
| radio replay (20 min MP2) | plays, 8 MB client buffer full | plays, 16 MB handed out, nothing dropped |

With several clients the slowest one paces (as TCP backpressure does
today). A client that takes none of its waiting data for 10 s is closed
(`kStallUs`): waiting data is what the plugin queued for it and what the
kernel has not sent yet (`SIOCOUTQ`: with PACE the 3 s VDR hands out fit
into the socket buffer, the plugin queue stays empty). A frozen client
(suspended machine, hung process) stopped replay for every client before,
through the queue or, as the clock client, through PACE (bench checks
`frozen_other_hd`, `frozen_clock_hd`). A client whose position moves is
not stalled, even when nothing moves on the wire (a radio replay with full
buffers): CLOCK clients report it, others are sent `GETSTC` once data has
stood for 5 s. A paused replay never counts (`radio_pause`).

A connection without a first line is closed after 10 s, and at most 16 of
them wait at a time (`kPendingUs`, `kMaxPending`); a client that opens no
data connection is closed after 30 s (`kNoDataUs`). Every one takes a
descriptor of the VDR process, which needs them for recordings (bench
check `idle_connections`).

A clock client that takes its data but whose picture does not move (it
never showed the first picture, so it sends no report) held PACE for good; when PACE has held VDR back for 5 s without a
break, the plugin takes the clock from the next CLOCK client, or paces by
the queues alone if there is none (`PaceWatch`, bench check
`stuck_clock_hd`). The client gets the clock back once its picture moves;
`PLUG mpvfe STAT` marks it `stuck` until then.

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
| `cOsdProvider` | true-color OSD when every client announced ARGB (or none is connected), sent as ARGB RLE (or HDMV for palette skins) with dirty rectangles; `CanHandleAreas` gives the same answer for 32 bpp; clients without ARGB get a true color OSD reduced to 256 colors; a copy of each true-color OSD is kept and re-sent whole to a client that connects (xineliboutput re-sends only the dirty pixmaps) |
| keys | `KEY` lines into `cRemote`, both key name schemes |

**Primary client.** With several clients one of them provides the clock:
the one configured as primary, else the first connected that has shown a
picture. The others are fed the same stream and are paced, but their
positions do not decide what VDR does. This removes the "first answer
wins" behaviour (a frontend on the VDR machine itself shifting resume
points). Implemented: the first ready CLOCK client from an address given
with `--clock-client`, else the first ready CLOCK client (bench check
`clock_client`; clients are told apart by address only: the protocol
carries no names). It also gets `MASTER 1` (without a CLOCK client the
first ready client does), so xine frontends play replay on a fixed clock
as with xineliboutput.

## Client side (vdr-mpvfe)

* Done: negotiates `EXT` and sends `CLOCK` reports (`Session::clock_line`);
  the server then no longer sends `GETSTC`, so the answers, pushes and
  margins of the old plugin stay as they are and are simply not used.
* Done: the mock (`testbench/mockvdr.py --ext`) offers CLOCK and answers
  position requests from the reports like the plugin, so `ctest` covers
  the client side both ways: trick play resumes at the reported picture,
  and the last mark checks pass over a slow link without any `GETSTC`.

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
  the picture, VDR's progress display (OSD dumps) and where Play resumes
  after pause and trick play. Its known failures with xineliboutput
  (progress ahead, the 1024-frame limit) pass with mpvfe. Live TV comes
  from the iptv plugin (`testbench/vdr/livetv.sh` loops the SD and HD
  recordings in real time over UDP): channel switches and a client
  joining a running channel (it covers the 2.8 PAT/PMT loss, a known
  failure of xineliboutput: first picture after 4.4 s). Also: key 9 to
  the last mark and Play there ("Pause at last mark"), a skip while
  paused (still picture), a jump in replay, the SD recording converted
  to the PES format of VDR before 1.7 (`testbench/vdr/ts2pes.py`), and
  `soak`. Still to add: the slow-link proxy.
* **Compatibility**: vdr-fbfe (xineliboutput's frontend, headless with
  `--video=none`; the protocol code of vdr-sxfe) alone in a replay (VDR's
  resume point from its position) and next to vdr-mpvfe in live TV and
  trick play; its log must show no protocol error. Found and fixed with
  it: `MASTER 1` for the timing client (else xine frontends tune their
  clock in replay), 32 bpp areas only when all clients have ARGB, and a
  256 color version of true color OSDs for clients without ARGB.
* **OSD on connect**: a client that connects while the main menu is open
  shows the same picture as one that saw it open (`osd_reconnect`;
  xineliboutput fails it: it re-sends only the dirty pixmaps, see
  docs/lessons.md).
* Measured against the old plugin as the baseline: replay speed before the
  last mark over 40 ms, time from Play at a mark to the first picture,
  progress display error after a jump.

## Getting there

Decided (2026-12-20): a new plugin, no fork, in a `plugin/` directory of
this repository; the real-VDR test bench comes first and is in place.

1. **Replay core with CLOCK and PACE**: device, stream to clients, keys,
   OSD; measured with the real-VDR test bench against xineliboutput.
   Done (above); `VDRFE_PLUGIN=mpvfe testbench/vdr/run.sh 2.8` runs the
   checks against it. Checked since: live TV, several clients, xine
   frontends (vdr-fbfe for vdr-sxfe), cutting marks and the last mark,
   still pictures, jumps, PES recordings, 30 min soak.
2. **GEN, primary client, `DrainDevice`**, live TV (PAT/PMT kept).
3. **Report the two 2.8 issues to VDR** independently.

## Open questions

* License: GPL-2.0-or-later like VDR, xineliboutput and vdr-mpvfe, so
  xineliboutput code can be reused with its copyright notices.
* Subtitles: VDR renders DVB subtitles into the OSD; teletext subtitles and
  `PlayTsSubtitle` need checking.
* Radio and audio-only recordings: flow control by the byte queue works
  (check `radio`); PACE and the clock without video (audio PTS) do not
  exist yet.
* UHD/HEVC bitrates: pacing by time keeps the byte queue large enough?
* Whether VDR's `cPtsIndex` limit also bites a well-paced device at 50 fps
  with long trick play runs.
