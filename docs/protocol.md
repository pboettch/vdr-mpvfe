# The xineliboutput network protocol (as used by vdr-mpvfe)

This describes the remote frontend protocol of
[vdr-plugin-xineliboutput](https://sourceforge.net/projects/xineliboutput/)
2.x as implemented by `vdr-sxfe` / `xine_input_vdr.c`, from the client's
point of view. It was written from the plugin sources (2.3.0) and verified
against a VDR 2.6.9 server. Only the parts vdr-mpvfe uses are covered in
detail; UDP/RTP/pipe transports and the HTTP/RTSP streaming modes are only
mentioned.

All multi-byte binary values are big-endian (network order).

## Discovery (optional)

UDP port 37890, broadcast. The client sends

    VDR xineliboutput DISCOVERY 1.0\r\n
    Client: <ip>:<port>\r\n
    \r\n

and servers answer with a **broadcast** to port 37890 (so the client must
listen on that port, with `SO_REUSEADDR`):

    VDR xineliboutput DISCOVERY 1.0\r\n
    Server port: 37890\r\n
    Server address: 192.0.2.10\r\n         (optional)
    Server version: xineliboutput-2.3.0\r\n (optional)
    \r\n

## Connections

Both channels are TCP connections to the server port (default 37890).

### Control channel

    C: CONTROL\r\n
    S: VDR-2.6.9 xineliboutput-2.3.0 OSDSTREAM READY\r\n
    S: CLIENT-ID 2\r\n

Instead of the greeting the server may answer `Access denied.\r\n` (client
address not in `plugins/xineliboutput/allowed_hosts.conf`) or
`Server busy.\r\n`.

The channel then carries CRLF-terminated text lines in both directions. The
server line `OSDCMD` is followed by binary OSD data (see below), so the
client parser has to switch to binary mode after that line.

### Data channel (TCP transport)

    C: DATA <client-id> 0x<ctrl-ip-hex>:<ctrl-port> <a.b.c.d>\r\n
    S: DATA\r\n

`ctrl-ip`/`ctrl-port` are the local address of the control connection
(the server does not check them today). After `DATA\r\n` the server sends
frames:

    u64 pos       stream position of the first payload byte
    u32 len       payload length
    u8  stream    0x00 = primary audio/video, 0x01-0x11 = PIP,
                  0xfd = padding, 0xff = in-band control message
    len bytes payload

The primary stream is MPEG-TS with VDR ≥ 1.7 (PES for old servers or the
media player). The first frame after connecting has `pos` 0 and holds the
current PAT and PMT, when the server has them: with VDR 2.8 live TV the
plugin drops them at every channel switch, and the stream then has none
(docs/lessons.md).

VDR forwards **only the selected audio track**, but the PMT lists all of
them, so a demuxer that waits for data on every PMT stream stalls. Players
should take stream information from the PMT and follow the audio PID that
actually carries data.

In-band control frames (`stream` 0xff, `pos` = 2^64-1) contain
`"<COMMAND>\r\n\0"`. They are used for messages that must be applied in
stream order: `DISCARD` (sent on both channels) and `BLANK`.

### OSD channel (optional)

A third connection with `OSD <client-id> 0x<ip>:<port> <ip>\r\n` (server
answers `OSD\r\n`) moves OSD commands off the control channel. vdr-mpvfe
does not use it.

## Client → server messages

| Message | Meaning |
|---|---|
| `INFO ARGBOSD RLE` | client renders 32-bit ARGB OSD with RLE compression (lets VDR skins use true color) |
| `CONFIG` | request the current settings; the server answers with a series of control lines ending in `CONFIG END` |
| `KEY <remote> <key>` | key press for VDR's remote `<remote>` (e.g. `KEY XKeySym Up`, mapped via `remote.conf`); optional suffixes `Repeat`, `Release` |
| `KEY <key>` | key press with a VDR key name (`KEY Menu`, `KEY Ok`, `KEY Channel+`) |
| `RESULT <token> <value>` | reply to a synchronous request (`SYNC`, `FLUSH`, media player requests) |
| `STC <pts>` | reply to `GETSTC`: current presentation time, 90 kHz |
| `GRAB <token> <size>` + data | reply to `GRAB` (screenshot); size 0 = not supported |
| `CLOSE` | disconnect |

`vdr-sxfe` sends keyboard input as `KEY XKeySym <X keysym name>` with
`Alt+` and `Ctrl+` prefixes (in that order) when those modifiers are held.

## Server → client messages

| Message | Meaning / expected client reaction |
|---|---|
| `NOVIDEO 0\|1` | audio-only (radio) channel |
| `LIVE 0\|1` | live TV (stream arrives in real time) vs. replay (server is flow controlled by the client) |
| `TRICKSPEED <n> [Backwards]` | 0 = pause, ±1 = normal, n > 1 = slow motion (1/n), n < -1 = fast (every n'th frame / n× speed), `Backwards` = I-frames in reverse order |
| `STILL 0\|1` | still picture mode. A still picture (VDR's `Goto` while paused, e.g. keys 1/3 in a paused replay) comes as `TRICKSPEED 1`, `DISCARD`, `STILL 0`, `TRICKSPEED 1`, `STILL 1`, `SYNC`, then the frame (PAT, PMT, video; a TS recording keeps its PTS, PES gets PTS 0) three times on the data channel, then `FLUSH 60 <pos> 0`: the picture is complete once the FLUSH position has arrived |
| `DISCARD <pos> <frames>` | flush: drop everything buffered and all data with stream position `< pos` (channel switch, seek, mode change). Sent on the control channel and in-band; apply once |
| `STREAMPOS <pos>` | set the stream position (flush) |
| `BLANK` | (in-band) show a black picture |
| `FLUSH <timeout-ms> <pos> <frames>` | wait until data up to `pos` has arrived and been played; reply `RESULT <token> <buffers left>` (0 = drained) |
| `SYNC` | reply `RESULT <token> 1` once all previous messages have been processed |
| `TOKEN <n>` | token for the next `RESULT` |
| `GETSTC` | reply `STC <pts>` (used by VDR to time DVB subtitles drawn via the OSD) |
| `VOLUME <0-100> [SW]` | volume (SW = software volume) |
| `AUDIODELAY <ms>` | audio delay |
| `DEINTERLACE <method>` | deinterlacer (`none` = off) |
| `OSDCMD` + binary | OSD command (below) |
| `GRAB <JPEG\|PNM> <quality> <w> <h>` | screenshot request |
| `PLAYFILE`, `GETPOS`, `GETLENGTH`, `GETAUTOPLAYSIZE`, `SEEK` | media player (plays files from the server via HTTP); vdr-mpvfe answers `RESULT <token> -1` (not supported) |
| `CONFIG END` | end of the configuration block |
| `AUDIOCOMPRESSION`, `AUDIOSURROUND`, `SPEAKERS`, `EQUALIZER`, `POST`, `OVERSCAN`, `VIDEO_PROPERTIES`, `SCR`, `HDMODE`, `CLEAR`, `MASTER`, `AUDIOSTREAM`, `SPUSTREAM`, `SUBSTREAM`, ... | xine specific settings, ignored by vdr-mpvfe |
| `MASTER 1` / `MASTER 0` | the client is (no longer) the timing master: xine frontends then play replay on a fixed clock instead of tuning it to their buffer fill. xineliboutput sends it to the first TCP client, the mpvfe plugin to the CLOCK client, else the first one. `SCR Sync 90000` (end of `CONFIG`) starts the live sync of xine frontends |

## Trick play

Fast forward and fast rewind arrive as `TRICKSPEED -n Backwards` (the plugin
sets `Backwards` after every flush, also for fast forward) and mean: only
I-frames follow, without audio, in display order of the trick direction.
Their PTS jump forward or run backwards. The xine client ignored them and
showed every picture for 12 frame durations / n. vdr-mpvfe does the same
with a timestamp-driven player:

* video PES timestamps are rewritten onto an even timeline (`TsRetimer`),
  and `GETSTC` answers with the original PTS of the picture on screen, so
  VDR's progress display follows;
* for H.264, `frame_num` and `pic_order_cnt_lsb` are renumbered in the
  slice headers (`H264Renumber`): when rewinding, the pictures would
  otherwise count backwards and the decoder drops every one of them as
  "out of order";
* audio tracks are disabled while it lasts;
* the player shows each picture as soon as it is decoded: no buffering
  pause after an underrun, short stream probing, single-threaded software
  decoding with `low_delay` (pictures arrive a few per second, and frame
  threads or reordering would hold several of them back);
* until the first picture is shown, `GETSTC` answers with the PTS of the
  first trick picture, so a quick Play resumes where trick play began.

`GETSTC` goes to all connected frontends; the server takes the first
`STC` reply. VDR resumes replay after trick play (and saves the resume
point) at the frame closest to it. After a flush nothing is on screen
until the next picture (mpv's position is 0 until then, which would send
VDR to the start). Outside trick play vdr-mpvfe then answers 2 s before
the frame expected first: the first PTS of the new data, or the last
position while no data has arrived. VDR 2.8 compares every answer with
the last cut mark after Play there, and the last position (the still
picture at that mark) paused replay before anything was shown. The first
`GETSTC` after a flush waits up to 150 ms for the new data, which comes
on the data connection 25-40 ms behind the control lines. Unasked `STC`
lines (below) are sent only once something of the new stream is known.

The plugin does not match replies to requests: `GetSTC` clears its
future, sends `GETSTC` and waits (300 ms) for the next `STC` line from any
frontend. An `STC` line sent unasked is accepted silently. While the
server polls, vdr-mpvfe sends `STC` every 3 ms for 250 ms after each
`GETSTC`, so a request is answered within a few milliseconds instead of a
network round trip. A pushed line sent shortly before the server flushes
arrives after the flush and answers the next request with the old
picture, so nothing is pushed from a key sent by the client until the
next flush arrives (at most 1 s).

`TRICKSPEED n` (n > 1) without `Backwards` is slow motion of the complete
stream, `TRICKSPEED -n` without `Backwards` fast play of the complete
stream.

## OSD commands

After the line `OSDCMD\r\n` follow a header, an optional palette and optional
bitmap data:

| offset | size | field |
|---|---|---|
| 0 | 1 | header size (≥ 60, currently 62) |
| 1 | 1 | command |
| 2 | 1 | window handle |
| 3 | 1 | layer |
| 4 | 8 | pts |
| 12 | 4 | delay_ms |
| 16 | 2+2+2+2 | x, y, w, h |
| 24 | 4 | datalen |
| 28 | 4 | num_rle |
| 32 | 8 | data present (pointer value on the server, ≠ 0 means present) |
| 40 | 4 | colors |
| 44 | 8 | palette present (≠ 0) |
| 52 | 2×4 | dirty area x1, y1, x2, y2 |
| 60 | 1 | flags (0x01 YUV palette, 0x02 refresh, 0x04 unscaled, 0x08 unscaled low-res, 0x10 top layer) |
| 61 | 1 | scaling |

Then `colors × 4` palette bytes (if present) and `datalen` data bytes (if
present).

Commands: 0 Nop, 1 Size (OSD reference size w×h, e.g. 1280×720),
2 Set_RLE, 5 Close (ignore when the refresh flag is set), 7 Commit, 8 Flush,
9 VideoWindow, 10 Set_HDMV, 11 Set_LUT8, 12 Set_ARGB, 13 Set_ARGBRLE.
Set commands create or replace window `wnd` at (x, y) with size w×h.

Palette entries are 4 bytes: `g, b, r, alpha` for RGB palettes and
`cb, cr, y, alpha` (BT.601) when flag 0x01 is set.

Bitmap formats:

* **Set_RLE** (network RLE): elements of `[len][color]`; `len` is one byte
  (< 0x80) or two bytes with the top bit set (15 bit); `color` is a palette
  index. Runs fill the bitmap in raster order.
* **Set_HDMV** (Blu-ray PG RLE of a LUT8 image; the server converts LUT8
  OSDs to this): a non-zero byte is one pixel of that color. `00` starts a
  code: next byte `b`: bit 7 = colored run (color byte follows the length),
  bit 6 = 14-bit length (second byte follows), bits 0-5 = length;
  `00 00` = end of line.
* **Set_ARGBRLE**: a non-zero first byte means a plain 32-bit pixel
  `A R G B`. `00` starts a code with the same length encoding as HDMV;
  bit 7 set = run of the following 32-bit color, clear = transparent run,
  `00 00` = end of line. Fully transparent pixels may have any color bits.

## Extensions of the mpvfe plugin

The server plugin in [`plugin/`](../plugin) speaks the protocol above and
offers extensions to clients that ask (design and measurements in
[server-plugin.md](server-plugin.md)). Its greeting ends with ` EXT`:

    VDR-2.8.4 xineliboutput-2.3.0 mpvfe-0.1.0 OSDSTREAM READY EXT

| Direction | Message | Meaning |
|---|---|---|
| C → S | `EXT CLOCK PACE` | right after `CLIENT-ID`, before the data channel; only when the greeting ends with `EXT` |
| S → C | `EXT CLOCK PACE` | the extensions enabled (a subset of those asked for, possibly none: `EXT`) |
| S → C | `CLOCKGEN <gen>` | after `CONFIG END`: the stream position of the last `DISCARD`, which a client connecting mid-stream missed |
| C → S | `CLOCK <gen> <pts> <speed> <age-us>` | the picture on screen: `gen` the position of the last `DISCARD` (or `CLOCKGEN`), `pts` its PTS (original PTS in trick play), `speed` in 1/1000 (0 paused and in I-frame trick play), `age-us` how old the value was when sent |

With CLOCK the server answers VDR's position requests from the reports and
sends no `GETSTC` to that client. With PACE it keeps VDR's read-ahead to 3 s
of playing time (8 pictures in I-frame trick play) beyond the reported
picture. Unknown lines go unanswered; `PIPE`, `RTP` and `UDP` data channel
requests are refused (TCP only).

## References

* xineliboutput sources: `frontend_svr.c` (server), `xine_input_vdr.c`
  (client), `tools/osd_command.h`, `tools/rle.c`, `tools/vdrdiscovery.c`
* vdr-mpvfe: `src/core/` implements everything above and is unit tested;
  `plugin/` is the server side of it.
