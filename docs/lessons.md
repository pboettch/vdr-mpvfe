# Lessons learned

What the real server, the plugin, mpv and ffmpeg do, found while building vdr-mpvfe against
VDR 2.6.9 with vdr-plugin-xineliboutput 2.3.0 and libmpv 0.42. None of it is visible from the
code alone, and most of it was expensive to find. Keep it current: add to it in the same change
that acts on a new finding. The wire format itself is in [protocol.md](protocol.md).

## Server and plugin behaviour

- **Only the selected audio PID is forwarded**, while the PMT lists all audio tracks. A demuxer
  that waits for every listed stream waits forever (see probing below).
- **After DISCARD/BLANK the demuxer starts from scratch.** On a channel switch the server sends
  the new PAT/PMT first. On a flush within the same stream (trick mode change, jump) it does
  not: the client repeats the cached PAT/PMT only when the new data does not start with a PAT.
  Inserting it always gave lavf two programs and the wrong audio.
- **Live TV and recordings since VDR 1.7 are MPEG-TS, recordings made by VDR before 1.7 are sent
  as bare PES packets.** The format can change at any flush (live TV, then replay of an old
  recording), so it is detected on the first data after every flush, not once per connection.
- **DVB subtitles are drawn by VDR into the OSD**; the player's own subtitles stay off.
- **Fast forward and fast rewind both arrive as `TRICKSPEED -n Backwards`** (the plugin sets
  Backwards after every flush, also for forward): only I-frames, no audio, PTS jumping forward
  or running backwards. VDR reads one I-frame per 0.4 s of recording in fast mode and sends as
  fast as the frontend's buffers accept: the frontend paces trick play. The xine frontend showed
  each picture 12 frame durations / n; vdr-mpvfe does the same (40 ms at n = 12).
- **The order on trick mode changes is DISCARD first, then TRICKSPEED**, so the stream has already
  been reopened with normal-play settings when the client learns about trick play. The session
  reopens the still empty stream once more when I-frame mode starts.
- **GETSTC goes to every connected frontend and the plugin uses the first `STC` reply**
  (`cXinelibServer::GetSTC`, a `cFuture` set by the first answer). VDR resumes replay after
  fast forward/rewind (`cDvbPlayer::Empty`: `FindIndex(DeviceGetSTC())`), shows the replay
  progress and saves the resume point from that value. A frontend on the VDR machine itself
  always answers first. With a vdr-sxfe running there, replay resumed ~24 s short of the
  picture shown (MPEG-2) or where trick play started (H.264), and for a while this looked like a
  VDR bug. With vdr-mpvfe as the only frontend it resumes within a second.
- **VDR keeps its own list of the frames it handed to the device (`cPtsIndex`, 1024 entries,
  32 bit PTS)** with the PTS of the first PES with a PTS in each frame's data (`TsGetPts`, any
  PID; each keyframe of a TS recording starts with PAT, PMT, then video). `FindIndex` returns the
  entry closest to the STC, or the last result when the list is empty.
- **At the start or end of a recording in trick play VDR polls GETSTC in a tight loop**
  (`cDvbPlayer::Action`, "Handle hitting begin/end of recording"; 30 per 100 ms, thousands
  of queries) as soon as it has *read* the first (last) frame. Rewinding, it switches to play
  when the STC maps to the first frame or has not changed for 3 s (`MAXSTUCKATEOF`), then
  `Empty()` resumes at the frame nearest the STC (`cPtsIndex::FindIndex` only knows frames
  already handed to the device); fast forward stops replay when the last frame is reported.
  Keys react late while it polls. Outside these loops GETSTC comes rarely (none at all during
  plain replay or trick play without the progress display). Test resume behaviour in the
  middle of a recording (`PLAY <n> 0:20:00`), and the start/end separately.
- **VDR 2.8 asks for the STC once per frame before the last cut mark** (2.8.4 `dvbplayer.c`,
  with "Pause at last mark" or "Skip edited parts" on): when the frame at the last mark is
  *read*, `EndPts` is set, and until `PtsDiff(DeviceGetSTC(), EndPts) <= 0` every turn of the
  player loop (one frame played) calls `DeviceGetSTC()`. The read-ahead buffer holds seconds
  of video, so that is several seconds of replay paced by GETSTC round trips. Over a remote
  link (WireGuard, DSL, WLAN; vdr-portal.de thread 137590, 2026-11) replay stalled at the
  same place of a cut recording each time. That user's server patch caches the STC for
  100 ms in `cXinelibServer::GetSTC`. With a stock plugin the client gets the same effect by
  sending `STC` lines unasked while the server polls (the plugin takes the next `STC` line
  after its request, docs/protocol.md): in the mock with a 40 ms round trip, replay ran at
  35 % of real time without that and at 97 % with it. VDR 2.6.9 has no `EndPts` (it stops
  reading at the last mark and polls only once the buffer is empty), so the stall cannot be
  reproduced that way on a 2.6 server. 2.6 polls on every turn for the last ~10 s of a
  recording in normal play, but by then it has sent everything and only waits, so replay is
  not slowed. Measured there (VDR 2.6.9, xineliboutput 2.3.0, 2026-12-13) with the client's
  answers delayed 40 ms: 22-23 requests/s without pushing, 390-580/s with it, so the stock
  plugin takes the pushed lines as answers. Simulate a slow link with a pipelined delay (a
  thread that answers later); sleeping in the reading thread queues every later line behind
  it and measures nothing useful. Other 2.8 changes: `FindIndex` ignores STC 0 outside still
  mode, and the end/start loop also asks `DeviceDrain()`. Sources: sources.debian.org has
  2.8.4 (git.tvdr.de needs JavaScript).
- **VDR 2.8: Play at the last cut mark froze replay before anything was shown** (vdr-portal.de
  thread 137622, 2026-12; reproduced with VDR 2.8.4 and either setting above). Key 9 jumps to
  the mark as a still picture ("Pause on mark jump"). Play then calls `Empty()` (DISCARD),
  reads the mark's frame again, which sets `EndPts`, and asks for the STC. Nothing of the new
  stream was on screen yet, so the client repeated its last position, the still picture.
  VDR took that as "STC reached `EndPts`", sent `TRICKSPEED 0` at once, and the screen stayed
  black until a second Play. Until the first picture of a new stream is shown the client now
  reports 2 s before the frame expected first: the first PTS of the new data, or else the
  last position (`Session::current_stc`). Neither "the old position" nor "one tick before
  it" is enough: a mark set in the editor can be any frame, and `EndPts` is that frame's first
  PTS. In the test recording the mark was a B-frame 4 frames (160 ms) before the I-frame VDR
  shows as the still picture. `FindIndex`/`FindFrameNumber` only know frames sent since the
  flush, so a position before all of them still maps to the first one (resume, progress,
  jumps).
- **Play from a still flushes only without IBP trick speed** (VDR 2.8.4 `cDvbPlayer::Play`:
  `Empty()` unless `DeviceHasIBPTrickSpeed()`; xineliboutput answers with its `ibp_trickspeed`
  setting, on by default, so the container's stock setup does not flush; the mpvfe plugin
  does). Without the flush, Play at the last mark (container, VDR 2.8.4, xineliboutput,
  2026-12-23) reads on after the still frame, asks for the position at once, gets the
  still's (the mark: correct, as nothing was flushed), pauses, and then sends the frames
  after the mark's I-frame. The client had ended the still's stream to show it, so they
  opened a new stream: B-frames without their I-frame, and a paused decoder that holds
  pictures back for reordering, so the screen stayed black. Now the client keeps what it
  handed the player for a still picture and starts a stream reopened after it with that
  data (`Session::still_data_`), and when paused with nothing of the stream shown it ends
  the stream after 500 ms of no data (`Session::tick`). Both were needed: either alone
  left `last_mark_hd` black.
- **VDR 2.6 flushes on Play at the last mark and then sends nothing** (2.6.9, "Pause at
  last mark", mpvfe plugin, 2026-12-23): DISCARD, STILL 0, no data, no position request,
  as VDR is already at the mark and stops reading there. xine keeps the last picture on
  screen over a flush; mpv showed black from the `loadfile` of the new stream on. The
  client now loads a new stream into mpv only when its first data arrives (or it is
  ended as a still picture); until then `keep-open` keeps the old picture, and `pause` is
  set again on loading (keep-open paused mpv at the end of the old stream). The session
  reports no position from the flush on, whatever is on screen.
- **xineliboutput skips and jumps from the frame VDR takes as shown**, which the
  1024-frame limit above puts ahead of the picture: key 3 while paused moved the SD picture
  60 s instead of 7, Yellow 32-34 s instead of 30 (container, both VDR versions). The mpvfe
  plugin's CLOCK has no such offset.
- **Old PES recordings for tests** (`testbench/vdr/ts2pes.py`): VDR 2.x still plays the
  format of VDR before 1.7 (`001.vdr` with PES packets, `index.vdr` with 8 byte entries:
  offset, frame type 1/2/3, file number, reserved; `info.vdr`, `marks.vdr`; directory name
  `YYYY-MM-DD.HH.MM.PP.LL.rec`). `vdr --genindex` handles TS only, so the script writes
  the index itself: one PES packet per frame from the TS recording, split where the
  length field overflows.
- **The data connection runs 25-40 ms behind the control connection** (LAN, measured: the
  in-band DISCARD came 37-40 ms after the control one). A GETSTC right after a flush usually
  comes before the new data. The first GETSTC of a stream waits up to 150 ms for it
  (`Session::wait_for_stream_data`; VDR gives up after 300 ms). After Play from a still at the
  last mark the first frame does not arrive at all before the next frames follow, and VDR
  asks before sending them, so the wait cannot replace the margin above.
- **Starting replay just after the last mark shows a wrong progress time** (VDR 2.8.4,
  `PLAY 78 5:02:30`, mark at 5:02:20): the display said 5:02:50 when 5:02:33 was on screen
  and then caught up at half speed. The client's STC was right, the recording's index and
  PTS are clean, and the same happened with an older client and with both replay settings
  off; mid-recording, 5:10:00 and 3:35:00 (inside a cut part) were right. Not explained, but
  not caused by the client.
- **Over a slow link, pushed `STC` lines must stop when a key is sent** (VDR 2.8.4 behind a
  delaying proxy, 40 ms round trip, 2026-12-20). The progress display asks every ~105 ms, and
  each request starts 250 ms of pushed lines, so they flow all the time while it is shown. At
  the still picture at the last mark, lines with that picture's position were still on the
  way when VDR flushed for Play, and the plugin took one as the answer to its first request
  after the flush: paused at once, black screen, as before the fix above (on a LAN that
  window is about 1 ms). Since the client sends the keys itself, it pushes nothing from a
  key until the next flush arrives, or for 1 s (`Session::key_sent`). Keys and pushed lines
  go out under one lock, so no line computed before a key follows it. Explicit answers are
  not affected: VDR's requests after the flush come behind the DISCARD on the same
  connection.
- **Play at the last mark is slow to show a picture with per-frame polling**: from Play to
  the pause at the mark took 2.2 s on the LAN (first picture after 0.7 s, then mpv waits for
  audio) and 4.8 s over 40 ms (1.6 s to the picture), against 0.15 s at an inner mark. VDR
  asked 500-1000 times a second, answered at once, yet sent little data meanwhile; the
  pacing is on the server side.
- **The progress display runs ahead when more than 1024 frames are buffered**: `cPtsIndex`
  keeps the last 1024 frames handed to the device. When the data between VDR and the screen
  holds more (plugin queue 2 MB, socket buffers, the client's 8 MiB, mpv's demuxer cache),
  `FindFrameNumber` finds nothing at or before the STC, falls back to `FindIndex`, and the
  progress shows the oldest frame still in the list: ahead of the picture, racing while the
  buffers fill (10 s in 1.5 s after a mark jump, 2026-12-20). 1024 frames of the SD MPEG-2
  test recording (2.6 Mbit/s) are only 13 MB; on the LAN about 11.5 MB were in flight. A
  proxy with 5 MB of its own socket buffer made it race; with 64 KB socket buffers and
  250 KB queued (40 ms, 20 Mbit/s, also with 300 ms stalls every 3-5 s like retransmissions
  after packet loss) the display was right. Low bitrates and 50 fps channels (1024 frames =
  20 s) are the most exposed; a link that buffers megabytes (bufferbloat, large TCP send
  buffers) can tip it. The container test bench (`testbench/vdr/run.sh`, 2026-12-20) shows
  it on the LAN-free loopback with VDR 2.6.9 and 2.8.4 alike: a 1 Mbit/s SD recording
  (1024 frames = 4.9 MB) shows the progress about 57 s ahead from the first display on, an
  H.264 720p50 recording at 4 Mbit/s (1024 frames = 20 s, 10 MB) about 6 s. With the
  client's queue cut from 8 MiB to 2 MiB the HD error dropped to 2 s and SD to 5.5 s: the
  client's own buffer is the largest share, but no client buffer size fixes low bitrates.
- **The pictures VDR still has buffered then trickle out** (an H.264 HD recording,
  2026-12-13): VDR reads ahead into a 2.5 MB ring buffer (`PLAYERBUFSIZE`), about 18 HD
  I-frames of 160-250 KB. The 48 pictures before the end of the read came within 0.6 s; once
  the GETSTC loop runs, the rest came at about 50 KB/s, 4 s per picture (10 TS packets at a
  time). Not the disk (NAS, 115 MB/s) and not the client (replies within 0 ms, nothing
  buffered). The picture on screen stood still for more than 3 s and VDR resumed there, at
  0:15-0:19 after 8.5 s; with more stalls rewinding "never finished". The client now reports
  the newest picture *received* while GETSTC comes in a tight loop during I-frame trick play
  (`Session::current_stc`): VDR plays on after about 4.5 s from the earliest picture it has
  sent (0:18 in that recording). Reaching 0:00 would need the server to send faster.
- **The plugin can be left in live mode during a replay** (seen once, 2026-12-13): an SVDRP
  `PLAY` while another replay ran gave `LIVE 1` right after the new replay started (the plugin
  derives the mode from VDR's ChannelSwitch/Replaying status messages, `device.c`). In live
  mode the server does not pace replay by the clients' buffers: it sent minutes of the
  recording within seconds, dropped what did not fit ("Packet corrupt" in mpv) and dropped the
  client after ~1000 overflows (`backgroundwriter.c`). A client cannot repair that. A client
  connecting sees the mode in the `LIVE 0/1` line of its handshake.
- **Replay jumps: keys 1/3 and Green/Yellow** (VDR 2.6.9 `menu.c`, `dvbplayer.c`). 1 and 3
  are `kMarkSkipBack/Forward`: adaptive skip (`AdaptiveSkipInitial` seconds; halved on a
  direction change unless `AdaptiveSkipTimeout` is 0, as on the test server, 15 s) via
  `MarkMove` -> `Goto(SkipFrames(n), !Play)`. Green/Yellow are `SkipSeconds` (60 s), which
  always plays on, also when paused. Both start from `FindIndex(DeviceGetSTC())`, so the
  position the client reports decides where a jump starts. Paused, `Goto` shows a still
  picture (`DeviceStillPicture`, sequence in protocol.md) and puts only that frame into
  `cPtsIndex`: further jumps from a still never depend on the reported position.
- **Replay to a remote client is paced only by TCP backpressure**: without a local frontend
  the plugin's `Poll` checks the writer queues (2 MB per client, `cTcpWriter`) and nothing
  else, and the client buffers up to 8 MiB. So right after a jump VDR hands out (and puts
  into `cPtsIndex`) many seconds of the recording before the first picture is on screen,
  and a position that is stale or wrong in that time picks a frame far from the one shown.
  `GetSTC` waits 300 ms (`REMOTE_STC_TIMEOUT`) and then gives VDR -1, as a 32 bit PTS
  0xFFFFFFFF: `FindIndex` then picks the frame closest to that by rollover distance, the
  first or the last one handed out depending on the recording's PTS range.
- **A slow link against the real server can be simulated without root** by a TCP proxy on
  the client machine that delays lines in both directions (pipelined, per chunk), limits the
  rate, and pauses delivery now and then like a retransmission after loss. Keep its own
  socket buffers small (32 KB) and its queue bounded: the kernel's autotuned buffers (5 MB
  were seen) add far more buffering than a real link and change what VDR sees.
- **On connect xineliboutput re-sends only part of an open menu** (whatever VDR redraws
  next). vdr-sxfe gets the same; not a client problem. Cause: `RefreshOsd()` on a new
  client calls `cXinelibOsd::Refresh()`, which sends Close (refresh flag) and Size, then
  `Flush()`; for a true-color OSD that renders only the dirty pixmaps
  (`cOsd::RenderPixmaps()`), usually none. Palette OSDs are re-sent whole. The mpvfe
  plugin keeps a copy of each true-color OSD and re-sends the changed area since it opened
  (bench check `osd_reconnect`: the client joining shows the same picture as the one that
  saw the menu open; xineliboutput: 26 % of the OSD differ). The mock does the same with
  `--ext` and sends no picture without it.
- **VDR's bitmaps belong to the thread that draws** and have no lock. The mpvfe plugin first
  re-sent palette OSDs from VDR's `cBitmap`s in its server thread: 7 % of the pictures sent
  while VDR moved the cursor were half drawn, and `Clean()` there takes VDR's dirty marks
  away. It now keeps a copy of palette OSDs too and re-sends that. Every `CONFIG` line makes
  the plugin re-send the OSDs, so one raw client can provoke this hundreds of times a second
  (bench `osd_palette_join`: each re-sent picture must be one VDR has shown).
- **True-colour OSDs are partial updates.** VDR skins redraw only the changed lines (e.g. two
  menu lines when the cursor moves). ARGB commands paint into a per-window canvas of the OSD
  size, as xine's `osd_manager.c` does; Close (without REFRESH flag) drops the canvas, Size
  starts a new one with the next update. Palette commands (RLE, LUT8, HDMV) replace the window.
- **VDR's stop-recording prompt ("Aufzeichnung beenden?") times out after ~10 s**: open and
  confirm it in one client run.
- **VDR 2.8 live TV reaches xineliboutput clients without PAT/PMT** (measured on the test
  VDR with 2.8.4 and xineliboutput 2.3.0, Das Erste HD, 2026-12-20: 15 s of stream dump
  held only the video and AC-3 PIDs, no PID 0, no PMT, also not right after connecting; mpv
  then found no video codec and played sound only). Cause from the sources: 2.6.9's
  `cDevice::SetChannel()` launches the transfer control and sends `MsgChannelSwitch(n)`
  before the main loop attaches it, so PAT/PMT came after the status message; 2.8.4
  attaches first, and `cTransfer::Activate(true)` sends PAT/PMT once, during the attach.
  xineliboutput's `ChannelSwitch(n)` → `SetTvMode()` → `Clear()` → `cXinelibServer::Clear()`
  → `SetHeader(NULL, 0, true)` then wipes the PAT/PMT just received (and the queued data);
  nobody sends them again, and clients connecting later get no header either. The
  `docs/protocol.md` promise of PAT/PMT in the first frame does not hold there. A headless
  client found the H.264 stream with `-o demuxer-lavf-analyzeduration=3 -o
  demuxer-lavf-probesize=5000000` (video after 4-5 s); not a fix.

### Writing an output plugin (found building `plugin/`)

- **VDR's replay calls the device's `Poll()` only after the device refused data**
  (`cDvbPlayer::Action`: `Sleep` is set when `PlayPes` returns 0). A device that accepts
  everything is never polled, whatever `Poll()` would say: the first pacing in `Poll()` alone
  left the SD progress display 3-6 s ahead. The play functions must refuse (return 0, or the
  bytes taken so far) at the start of a video frame; xineliboutput does the same in
  `PlayAny()` when its buffers are full.
- **Recordings without video need their own frame boundary for flow control**: refusing only
  at video PES starts left radio replays unthrottled: with a 20 min MP2 recording VDR handed
  out the whole 31 MB within 30 s, the plugin queue overflowed (data dropped) and the plugin
  closed the client. The device refuses at any audio PES start when there is no video PID,
  and in `PlayAudio()` for PES recordings: then 16 MB are handed out (plugin queue, sockets,
  the client's 8 MB buffer) and VDR waits. PACE does not apply: it counts video frames. The
  plugin's SVDRP command `PLUG mpvfe STAT` shows the bytes handed out and dropped.
- **`cDevice` has a virtual `Ready()`**, which VDR waits for at startup for every device. A
  helper of that name in the device class returned false without clients and VDR never
  finished starting.
- **VDR 2.8's `cDevice::PlayTs()` parses PAT/PMT itself and does not hand them on**: the
  device overrides `PlayTs()` to forward them (and keep them for clients connecting later).
- **The first FastFwd is the fastest speed** (Setup `MultiSpeedMode` off, the default):
  `TRICKSPEED -12 Backwards`, one frame per I-frame, so a recording with 1 s GOPs runs at
  25x once the device takes pictures as fast as the client shows them. At the end VDR waits
  for the device to drain, then **stops replay**; its resume point is then the start, and
  Play replays from the beginning. Tests of trick play need room before the end.
- **mpv's 3 held back trick pictures limit picture pacing**: with at most 4 pictures beyond
  the one reported, a new trick stream showed nothing, the client ended it after 0.5 s
  without data, reopened it with the next picture, and fast forward ran in bursts of 4. 8
  pictures run smoothly.
- **Interlaced HD broadcasts code pictures as two fields, one PES each** (PAFF; BBC Four HD,
  1080i H.264: 50 PES a second, the second field 1800 ticks after the first). VDR's index
  counts the pair as one frame and trick play hands out both in one `PlayTs()` call. PACE
  counted PES, so 8 "pictures" were 4, and it refused data at the second field's PES start:
  the client got the first field, ended the stream after 0.5 s without data, and the next
  stream began with the second field alone ("non-existing PPS 0 referenced", "Error while
  decoding frame", then mpv's "Cannot seek in this stream" while it looked for a last frame
  to show). Fast forward showed about 6 pictures a second, jerky. The plugin now counts a
  PES within 50 ms of the previous one as the same picture (as the client's `TsRetimer`
  groups them) and never refuses in the middle of a picture: 28 pictures a second, no
  errors. No encoder at hand writes field pictures; the bench's FIELDS recording gets the
  same PES layout from two slices per picture (`testbench/vdr/split_slices.py`).
- **A client that joins a paused replay gets no data until Play**: VDR is frozen and sends
  nothing, so the joining client shows the OSD but no picture. With mpvfe, Play then sent
  it nothing either: the clock still counted the data handed to the client that had left
  (up to PACE's 3 s), the new client could not report a picture without data, and PACE held
  VDR back for good. The clock now starts afresh when the CLOCK client changes, keeping the
  last position for VDR until the new client reports. VDR goes on from what it read last,
  so the new client starts after the paused picture: +4 s with VDR 2.8.4, +8 s with 2.6.9,
  although `cDvbPlayer::Play()` and `Pause()` are the same in both (cause not settled).
- **With CLOCK, resume after trick play is exact**: VDR resumes at the frame nearest to the
  position the plugin answers, and that is the picture the client last reported (measured
  0.0 s off after FastFwd and FastRew, SD and HD, VDR 2.6.9 and 2.8.4).
- **xine frontends (vdr-sxfe, vdr-fbfe) need `MASTER 1` in replay**: it sets their fixed
  clock. Without it they tune their clock to their buffer fill in replay as in live TV
  (`adjust_scr_speed`, also in a paused replay, where it logs `vdr_adjust_realtime_speed:
  assertion failed: this->is_paused is true`). xineliboutput sends it to the first TCP
  client and `MASTER 0` when that changes; mpvfe to the CLOCK client, else the first ready
  one. A second xine frontend next to the master tunes its clock in both plugins.
- **Skins ask `CanHandleAreas()` for 32 bpp and fall back to a palette** (LCARS): accepting
  32 bpp whenever `ProvidesTrueColor()` says no gave vdr-fbfe a true color OSD it cannot
  show (`ARGB overlay not supported by video driver`, then `invalid parameter in control
  message OSDCMD` and `OSD_Close(0): non-existing OSD`). Both must give the same answer.
- **An OSD opened while no client is connected is true color** (mpvfe says yes then, for
  skins that choose once; xineliboutput says no), and VDR does not reopen it when a client
  connects: VDR's channel display at startup is one. A client without ARGB overlays that
  connects while it is open gets it reduced to 256 colors (`src/core/quantize.cpp`).
  vdr-fbfe with `--video=none` and xine drivers without ARGB layers announce no
  `INFO ARGBOSD`.

- **One frozen client stopped replay for every client** (real VDR 2.8.4, 2027-01-01): a
  vdr-mpvfe on another machine stopped reading (829 KB unsent in the kernel, 2.1 MB in its
  plugin queue), and `Poll` waits until every client's queue has room, so replay stood after
  3-8 s on the other clients, with "Audio device underrun" in their logs. Live TV drops data
  for such a client instead. Had the frozen one been the clock client, PACE alone would have
  held VDR: it hands out 3 s, which fit into the socket buffer, so the plugin queue stays
  empty; only the kernel's unsent bytes (`SIOCOUTQ`) show it. The plugin now closes a client
  that takes none of its waiting data (plugin queue or kernel) for 10 s. Its clock starts
  when it connects: a first version counted from 0, and a client joining live TV or a paused
  replay (data already waiting for it) was closed at once (bench `live_join`,
  `join_paused_hd`). Data that waits is not enough either: on a radio replay (no video, so
  no PACE) the client's buffers fill, it takes data only as fast as it plays (24 KB/s), and
  TCP reopens the window only once much of the receive buffer is free, so nothing moved on
  the wire for more than 10 s and CI closed a client that played fine (VDR 2.6); paused,
  such a client takes nothing at all. So a moving position counts as progress (CLOCK
  reports; xine clients are asked with `GETSTC` once data has stood for 5 s), and a paused
  replay (`TRICKSPEED 0`) never stalls (bench `radio_pause`).
- **A clock client that reads but shows no picture held every replay** (real VDR 2.8.4,
  2027-01-01): the fullscreen vdr-mpvfe on the VDR machine lost its HDMI output (cable moved
  to another machine), its sound went to the S/PDIF sink, and from then on every replay stood
  at its first picture there: PulseAudio stream "Corked: yes", sink SUSPENDED, no decoding;
  live TV still played. Its picture never came, so it sent no CLOCK report (the client reports
  only once mpv has shown the stream), and PACE counted the 3 s from the first frame handed
  out: after about 5 MB of a BBC HD recording VDR got no more room, and the other client
  (which started and played) ran dry after 3.3 s. The clock client took every byte, so
  neither the queue nor `SIOCOUTQ` showed anything. Closing that client ended it at once.
  The plugin now takes the clock from another client when PACE has held VDR back without a
  break for 5 s (`PaceWatch`), and gives it back once that client's picture moves again
  (`ReportMotion`: two reports of one generation with different positions). A client
  frozen after its first picture does not hold PACE: it reports the same position with speed
  1000, and the server extrapolates from each report, so VDR goes on in real time.
- **"Skip edited parts" does not flush** (VDR 2.8.4 `dvbplayer.c`, also 2.3.3): at a cut VDR
  only sets `readIndex` to the next begin mark (`CutIn`), so the PTS jump within the stream.
  PACE compared the highest PTS handed out with the picture shown, took the jump for data
  handed out ahead and refused VDR until `PaceWatch` ended the hold after 5 s; the client had
  3 s, so the picture stood for 2.2-2.4 s at every cut of more than 3 s (bench, VDR 2.8.4;
  none with `--pace=0`). Reception gaps in recordings are the same case. mpv itself plays over
  the jump ("Reset playback due to audio timestamp reset").
- **Passthrough after a replay start stood at the first picture** (TrueNAS client, mpv 0.40,
  PipeWire 1.4.2, HDMI, seen once on 2027-01-01): from a live channel with AC-3 passthrough
  to a recording whose AC-3 track passes through too, mpv reopened `ao/pulse` with the same
  format, the ALSA device stayed PREPARED (never started), and `time-pos` stood with 1 s in
  the demuxer cache; without `--passthrough` the same replay played. Same family as
  "Reopening a passthrough stream on an idle PipeWire sink stalls", not yet repeated alone.
- **Passthrough stood after Stop -> live TV** (same TrueNAS client, one client connected,
  2027-01-01): in three of three runs mpv closed its output around the `loadfile` of the
  live stream and opened a new one 0.7 s later, just after the client switched to VDR's AC-3
  track; ALSA PREPARED, `time-pos` still. Suspending the sink for 0.1 s (`pactl
  suspend-sink <sink> 1`, then `0`) started it within 1.5 s, twice; the TV app now does that
  whenever a passthrough stream starts. `pactl list sink-inputs` does not list the
  undecoded stream there. A `-vv` run of the same sequence showed the client's part: the live
  stream started on the recording's track number (an MP3 track without data), and the AC-3
  track was selected 0.1 s later (next entry). That run kept one output and played, so what
  made mpv reopen in the stalled runs is not proven.
  With that fixed (the track chosen before decoders exist), Stop alone kept one output, but
  Stop and a channel 0.3 s later still stalled: the stream of the Stop had only a few bytes
  when the next DISCARD came, mpv read end-of-file while probing it ("Failed to recognize
  file format"), went idle, and closed the output; the channel's first data came 0.9 s later
  and mpv opened a new output, which stood. Stalled in all five such changes of that run.
- **A stream replaced before mpv opened it must not end**: its reader waits until the next
  `loadfile` cancels it (the stream callback's `cancel_fn`); mpv then aborts the open ("Opening
  failed or was aborted") and goes straight to the next file, with the output kept. Only a
  stream mpv has opened (its `on_preloaded` hook ran) ends at once on a restart, so that
  `keep-open` shows its last picture. The mock reproduces it with Stop (`stop_replay`: PAT/PMT,
  then no data for 1.2 s, also for a channel switched to meanwhile).

## mpv, libmpv and ffmpeg

- **Probing**: `demuxer-lavf-probe-info=nostreams`, small probesize and `analyzeduration` 0.5
  make channel switches take ~0.2 s instead of ~1.6 s (waiting for audio tracks that never come).
- **Bare PES is not detected reliably**: lavf's `mpeg` probe scores a video-only PES stream 25,
  below mpv's acceptance threshold 26, so mpv kept probing ever larger blocks and never played.
  When the session sees PES it tells the player, which opens the stream with
  `demuxer-lavf-format=mpeg`.
- **Never change `hwdec` (and similar decoder options) at runtime on the live stream**: mpv
  reinitialises the decoder with a seek, which a non-seekable stream cannot do ("Cannot seek in
  this stream"), and playback stops. Per-stream settings go as file-local `loadfile` options
  (`loadfile url replace -1 "opt=val,..."`, mpv ≥ 0.38 syntax; values containing `=` or `,`
  quoted as `%<len>%value`).
- **Joining live TV between two keyframes made mpv give hardware decoding up** for the whole
  stream: every picture before the first SPS/PPS is an error ("non-existing PPS 0 referenced",
  "no frame!"), and after 3 in a row (`hwdec-software-fallback`, `vd-lavc-software-fallback`
  before mpv 0.40) mpv decodes in software. Measured on live TV with mpv 0.40, ffmpeg 7.1 and
  an Intel GPU: 5 to 32 errors per channel change. The client sets 100, which is 2 s at 50
  pictures/s. The cost: mpv keeps the first packets for a retry in software only while the
  limit is 32 or less, so a stream the hardware cannot decode at all (measured with H.264
  High 10) loses its first keyframe and starts a GOP later, 2.2 s instead of 1.1 s with 1 s
  GOPs. With mpv 0.42 and ffmpeg 9.1 the same streams gave no error: reproduce it with the
  older versions. Recordings start at a keyframe and never had it.
- **`time-pos` is 0 until the first picture of a new stream is shown.** Answering GETSTC with it
  sends VDR to position 0 (resume point, progress). `MpvPlayer::stc()` returns -1 until
  `MPV_EVENT_PLAYBACK_RESTART`, and the session then repeats the last position it reported.
- **A position of the old stream must never go out under the new generation.** Two races
  did that right after a DISCARD: `Session::clock_line` read mpv's position outside its lock
  and named it with the generation of a DISCARD handled meanwhile; and a
  `MPV_EVENT_PLAYBACK_RESTART` of the old stream (TRICKSPEED 1 changes its audio track just
  before the DISCARD) set "shown" after the switch. The mpvfe plugin then took the client
  for seconds behind and PACE held VDR back: against the real VDR, 1 Play in 10-20 after
  fast forward or rewind stood 1-4 s without a picture (VDR handed out 130-250 KB in that
  time, 10 MB otherwise). The session now drops a position read across a generation
  change, and a playback restart counts only after the `START_FILE` of the last
  `loadfile` (its playlist entry from the command reply): 28 of 28 Plays then showed the
  first picture within 0.1 s. The bench's synthetic recordings hit it rarely (2 early
  reports in 27 Plays, no stall). A few instructions of the second race were left: "is
  this the current file?" and "shown" were two flags, and a restart between the check and
  the store marked the new stream as shown. `ShownStream` keeps the generation shown and
  compares it, which no order of the two threads can confuse.
- **Slow I-frame trickles stall mpv** in several independent ways, each one found in turn:
  - lavf probes for `analyzeduration` of stream time, i.e. ~12 pictures: use 0.05 s;
  - frame threading delays the first output by one picture per thread: one thread;
  - hardware decoding forces several threads and queues (VA-API: 4 threads whatever
    `vd-lavc-threads` says): software decoding, cheap for a few I-frames per second;
  - the decoder holds pictures back for B-frame reordering: `vd-lavc-o=flags=+low_delay`
    (safe: I-frames only, renumbered in order);
  - after every underrun `cache-pause` waits for a second of stream time (25 pictures):
    `cache-pause=no`;
  - a selected audio track waits forever for audio data: `aid=no` during I-frame trick play.
- **H.264 decoders drop rewinding I-frames** as "no picture ooo" (out of order): their POC and
  `frame_num` count backwards. Rewriting `frame_num` and `pic_order_cnt_lsb` in the slice
  headers (fixed width, rewritten in place, checked for emulation prevention) makes them count
  up. Broadcast streams use open GOPs (non-IDR keyframes with recovery points); with those, even
  fast forward fails without renumbering.
- **The last trick pictures are held back until more data follows**: lavf's TS demuxer
  completes a video PES (length 0, unbounded) only when the next one starts, and mpv shows a
  frame only when the next one is queued, so the picture on screen was 3 pictures behind the
  last one received. During trick play that only delays the position; at the start of a
  recording, where nothing follows, the first frame was never shown and VDR resumed after 3 s
  from the wrong frame. The session ends the stream after 0.5 s without trick data
  (`Session::tick`); at EOF mpv shows everything it holds and stays on the last picture
  (`keep-open`, with `keep-open-pause=no` so that a following stream plays). On the real
  server data rarely stops (it trickles, see above), so the reported position matters more.
- **DTS must equal PTS for retimed trick pictures**: keeping the original PTS-DTS offset makes
  DTS go backwards between the second field of one picture and the next picture.
- **MP2 audio is opened with the `mp3float` decoder** (stream type 0x03 maps to MP3 without full
  probing). Fine: FFmpeg's MPEG audio decoders handle all layers. The single "Error decoding
  audio" after a switch is the cut-off first frame.
- **Dolby passthrough is `audio-spdif`**, off by default, so without it mpv decodes AC-3 to
  PCM. vdr-sxfe users had it from xine's `audio.device.pulseaudio_a52_pass_through:1`; the
  client does not read xine's config or (without `--use-mpv-config`) `mpv.conf`. PulseAudio
  lists what a sink takes under "Formats" (`pactl list sinks`): an HDMI sink typically
  `pcm` and `ac3-iec61937`, no E-AC-3. `--ao=pcm` writes the IEC 61937 bursts to a file
  (sync words `72 F8 1F 4E`, then the data type: 1 = AC-3, 21 = E-AC-3), which the
  integration test checks.
- **A refused passthrough codec stalls playback** (mpv 0.41, mock stream): `ao/pulse`
  "Stream failed", "Falling back to PCM output", the decoder opens, then no audio and
  `time-pos` stays 0 while the backlog grows. With the client's `ao` list (named driver plus
  a trailing comma) mpv first tries `pipewire`, which accepts the format, reports "no target
  node available" and stalls the same way. So `--passthrough` must list only what the output
  takes; the bare option means AC-3 only.
- **Passthrough needs `ao=pulse`, without fallback drivers** (real VDR machine, mpv 0.40,
  PipeWire 1.4.2 with pipewire-pulse, HDMI sink with `ac3-iec61937`): mpv's default
  `pipewire` output took AC-3 and stalled audio and video; `pulse` played it, as xine did.
  `--passthrough` therefore sets `ao=pulse,alsa` (or the `--ao` given, without the trailing
  comma that lets mpv try its own choice).
- **Pausing a PulseAudio passthrough stream loops the last buffer** on the HDMI output, and
  after two or three resumes playback stopped: mpv corks the stream on pause. With
  `audio-stream-silence=yes` mpv keeps the stream running and writes silence while paused;
  five pause/resume cycles on the real machine then played on cleanly. Never combine it with
  `--ao=pcm`: that output is not timed, so the silence fills the disk at full speed.
- **Reopening a passthrough stream on an idle PipeWire sink stalls** (PipeWire 1.4.2,
  pipewire-pulse, HDMI): after fast forward the new stream and the sink both show "running"
  in `pw-dump`, but nothing is drained; mpv reports "audio ready" and `time-pos` never moves.
  It works when the sink was suspended in between (fast forward longer than the ~5 s
  suspend timeout) and when the stream stays open. Without passthrough there is no problem.
- **mpv closes its audio output whenever no audio track is selected** (mpv 0.40
  `mp_switch_track_n`: `if (!track) uninit_audio_out(mpctx);`, and `reinit_audio_chain` for
  a file without one). It keeps it across `loadfile` when the next file's track has the same
  output format (default `gapless-audio=weak`). The old `aid=no` for I-frame trick play
  therefore closed and reopened the passthrough stream on every fast forward / rewind.
- **mpv starts a new file on the previous file's track number** (mpv 0.40): selecting a
  track at runtime also sets the `aid` option, so the next `loadfile` picks the same number.
  Tracks are numbered in PMT order, and VDR sends data only for its selected track, so after
  a recording -> live or channel change that number can be a track without data (3sat HD:
  the recording's AC-3 track 2 became an MP3 track). The client used to switch to VDR's track
  when its first packet arrived, 0.1 s into the new stream (and first applied the old
  stream's PID). Now it holds mpv's `on_preloaded` hook, which runs after the tracks are
  known and before decoders and the audio output are set up, until the session reports the
  new stream's audio PID (at most 0.5 s), and selects it there: mpv opens the right decoder
  at once, with no track switch. Not for I-frame trick play (no audio of its own) or PES.
  The session reports the PID again for every stream, not only on a change.
- **xine never closed its output in trick play**: xineliboutput's `set_trick_speed` only
  changes the speed of the same xine stream, xine's audio_out drops audio at non-normal
  speed ("silent trick") with the driver open, and its PulseAudio output corks on pause and
  reuses the stream when reopened with the same format (`ao_pulse_open`).
- **So with passthrough the client fills trick play with silent frames** of the track's codec
  (AC-3 or E-AC-3, 48 kHz stereo, 32 ms, one FFmpeg-encoded frame repeated) on the
  synthetic timeline of the retimed pictures, from the first picture to one picture interval
  past the newest, and the track stays selected: mpv keeps one passthrough output through
  fast forward, rewind, jumps and channel/recording changes. Measured on the real machine:
  one output for a 95 s session of all of these. DTS and TrueHD tracks still get `aid=no`.
- **A stalled mpv blocks VDR**: the client stops reading once its buffer is full, VDR's
  replay then waits behind the TCP connection, and on live TV the plugin closes the
  connection after ~10 s; with reconnect the client was dropped every ~10 s while mpv stayed
  stalled.

- **A still picture needs the end of the stream to be shown**: `STILL 1` arrives before the
  picture, and ending the stream there (as the client did) gave mpv an empty stream: a
  black screen after every jump in a paused replay. The session ends it at the `FLUSH` that
  follows the picture (or after 0.5 s without data); mpv shows the first of the three
  copies and drops the others ("Invalid video timestamp", same PTS).

- **glibc's malloc arenas made the client grow with zapping** (container soak, VDR 2.6,
  2026-12-23): glibc gives allocating threads their own arena, up to 8 per core, and mpv
  starts new demuxer and decoder threads for every stream. Memory freed in one arena was
  not reused by the next stream's threads: two clients grew by 112 MB in 30 min of channel
  switches, replay and trick play (17 rounds), about 10 MB per round. LeakSanitizer found
  nothing at exit. The client now sets `M_ARENA_MAX` to 2 at startup (unless
  `MALLOC_ARENA_MAX` is set): 23 MB in the same 30 min, 14-19 MB on VDR 2.8 and flat for
  the last half. One arena gave about the same. `-v` logs the heap in use against what
  malloc holds every 60 s (`memory: heap in use`). A stream that makes no sense (SD and
  HD packets interleaved on the same PIDs, as the iptv bench sent after the PC resumed
  from suspend) costs more: the heap levelled off at 112-117 MB, RSS rose from 249 to
  272 MB in 4 min, slower each minute (mock, 2026-12-24). The demuxer held nothing
  (cache 0 s): decoder state. The soak allows 40 MB after its first round; a PC that
  suspends during it spoils the run (the iptv senders catch up at full speed).

## Window and desktop

- **mpv keeps the cursor visible over an input section's mouse area**: a section enabled by
  `enable-section` covers the whole window unless the command gets `allow-hide-cursor`
  (mpv 0.40 `input.c`, `mp_input_get_mouse_event_counter`), so `cursor-autohide` never
  fired and the pointer stayed on the fullscreen picture. mpv's x11 output also hides the
  cursor only in a window that has the focus (`vo_update_cursor`): on Xvfb without a window
  manager the test gives the window the focus itself.

- **vdr-sxfe quits on Escape** (in remote mode), so users map VDR's Back to BackSpace;
  vdr-mpvfe does the same.
- **A Wayland client cannot position its window.** With a position in `--geometry` the client
  unsets `WAYLAND_DISPLAY` before mpv starts: mpv then skips its Wayland contexts (it checks
  the variable, no fallback to the `wayland-0` socket) and opens the window through Xwayland
  with its usual choice otherwise (`x11vk`, or `x11egl` with `gpu-api=opengl`). Forcing
  `gpu-context=x11egl` instead broke `-o gpu-api=vulkan` (mpv fell back to `xv`). mpv parses X
  geometry like X does, including `+-40` (40 px above the top edge), and puts it into
  WM_NORMAL_HINTS.
- **macOS: libmpv opens no window unless the main thread runs the Cocoa event loop**: mpv's
  macOS outputs (`--vo=gpu-next`, `gpu`) create and drive their window through AppKit from
  the main thread, so with the client's own loop there (`player.run()`) no window came up
  (reported by stegro on vdr-portal.de, 2026-12). The client now runs on a worker thread and
  `main()` runs `[NSApp run]` (`src/app/macos_app.mm`), as a regular app (Dock icon, keyboard
  focus); when the client is done it stops the loop from the main queue and posts a dummy
  event, because `run` looks at the stop flag only after an event. Skipped with `--vo=null`,
  and `--version`/`--help` return before it.
- **KWin (KDE Plasma, Wayland session) keeps new windows inside the screen**: a window asked
  at y = -40 lands at y = 960, whatever the hints (`PPosition` as mpv, `USPosition` plus
  `XMoveWindow` after mapping as vdr-sxfe; checked with a plain Xlib window). Users who placed
  vdr-sxfe at a negative offset to hide its title bar get that with `--no-border`: KWin puts a
  borderless window right below its top panel.

## Building

- **Homebrew's pkg-config gives libmpv's version but no flags**: `mpv.pc` lists `libarchive`
  in `Requires.private`, and Homebrew's libarchive is keg-only, so its `.pc` is not on the
  search path. `pkg_check_modules` still sets `MPV_FOUND` (from `--modversion`), but with
  empty include and link flags, and the build fails on `mpv/client.h`. CMake uses the
  pkg-config result only when it has libraries, else it searches `/opt/homebrew` and
  `/usr/local`.
- **A frozen client holds up VDR's thread.** `SYNC` and `FLUSH` wait up to 1 s for a reply,
  and a paused client is never closed as stalled: with a stopped client, 5 still pictures in
  a paused replay made VDR wait 12 times. Now it waits once; the client counts again as soon
  as it sends anything (bench `frozen_paused_hd`). The container has no syslog, where "no
  reply to ..." goes: the check binds `/dev/log` itself and reads it in a thread (unread, the
  socket's short queue blocks VDR).
- **A server that vanishes leaves the connections open**: without keepalive settings of its
  own the client showed its last picture for 2 h (system default), or about 15 min when it had
  sent something that was never acknowledged (CLOCK lines). Keepalive sends no probes in that
  second case; the data connection, on which the client never sends, notices it all the same.
  The integration check `dead-server` cuts the line with `ip link set lo down` in a network
  namespace (`unshare -rn`, no root needed; Ubuntu 24.04 may forbid it: skipped).
- **MSG_NOSIGNAL and SIGPIPE on macOS**: older SDKs lack `MSG_NOSIGNAL`; `SO_NOSIGPIPE` on
  the socket is the macOS way to keep a write to a closed connection from raising SIGPIPE.
- **dylibbundler leaves libmpv with a duplicate LC_RPATH**: it rewrites every rpath to the
  `-p` folder, and Homebrew's libmpv has two (Swift runtime paths), so the bundle gets
  `@executable_path/libs/` twice and dyld refuses to load it ("duplicate LC_RPATH"). The
  CI package step keeps one, adds `/usr/lib/swift` back and re-signs; running the packaged
  binary (`--version`) in CI is what catches a bundle that does not load.
- **Debian VDR plugin packages**: plugins load from `/etc/vdr/conf.d/*.conf`, on Debian
  symlinks to `/etc/vdr/conf.avail/<plugin>.conf`; VDR's `args.c` takes only names ending
  in `.conf` and skips lines starting with `#`, so renaming a link to `.off` disables a
  plugin. `dh --with vdrplugin` (vdr-dev) adds the `vdr-abi-<version>` dependency (apt
  installs the package only next to that exact VDR build: `vdr-abi-2.8.4-fnu0` for
  vdr-portal's 2.8.4; VDR itself checks only the API version, 14)
  and enables the plugin on its first install via `debian/<pkg>.vdrargs`, unless the entry
  there says `DISABLED`. mpvfe uses that: it takes xineliboutput's port, so enabling it
  next to xineliboutput would break VDR's output after an `apt install`. `vdr` has no
  option to point at another args directory; test a plugin's options with
  `vdr -L <dir> -P "mpvfe ..." -V`.

## Testing

- **Live TV in the container without DVB hardware**: the iptv plugin's EXT protocol runs a
  script per channel (`<resource dir>/plugins/iptv/<script> <A> <udp port>`) that sends a
  TS over UDP; `ffmpeg -re -stream_loop -1 -c copy` loops a generated recording in real
  time (`testbench/vdr/livetv.sh`). Its FILE protocol reads with a fixed delay and is not
  paced. Debian 13 has no iptv package for VDR 2.6: vdr-portal's source package builds
  against 2.6.9 too.
- **iptv's EXT script can run twice for one tuning** (VDR 2.6): two senders on one UDP port
  interleave two streams and the client plays at half speed. `livetv.sh` keeps one sender
  per port. Seen in the bench, not on a real server: after a live start on VDR 2.6 the
  client sometimes holds the first picture up to about 1 s while its buffer grows from 0.3
  to 1 s, then runs in real time (open, client side).
- **vdr-fbfe runs headless** with `--video=none --audio=none --nokbd` (it only complains
  about `/dev/tty`); vdr-sxfe needs an X server even with `--video=none`. Both use the same
  protocol code (libxine2-xvdr), so vdr-fbfe stands in for vdr-sxfe in the bench. It
  cannot show ARGB OSDs. VDR's resume file reads `I 899` (frames) after Stop, 10 s
  (RESUMEBACKUP) before the position the device reported.

- **Before blaming the client for picture distortions in a replay, read the recording's
  `info` file**: VDR 2.6 stores the stream errors it counted while recording as `O <n>`.
  A WDR HD recording with `O 4986` showed distortions and lavf's "Packet corrupt" / "PES
  packet size mismatch"; other recordings on the same machine had 0-150.
- **A test proves something only if it fails without the fix.** The trick play test was checked
  by switching off H.264 renumbering; the STC 0 check passed with the old client until the mock
  polled the position after Play like VDR does.
- **Test media must look like broadcasts**: open GOP, non-IDR keyframes, B-frames. With
  closed-GOP IDR frames the rewind bug does not show.
- **The mock must reproduce the server behaviour the client depends on**: DISCARD before
  TRICKSPEED, video-only I-frames, trick play starting and resuming at the keyframe nearest to
  the client's STC, position polling during trick play and for a while after Play, the trickle
  of buffered pictures at the start of a recording, the per-frame polling before the last cut
  mark (`--last-mark`, VDR 2.8, with `EndPts` 4 frames before the mark's I-frame, and key 9
  to jump there), the data lagging the control lines (`--data-lag-ms`) and the first frame
  after Play from a still held back until the next one. `--rtt-ms` makes every control line take effect late, like a
  slow link: each GETSTC then costs a round trip, lines in flight still follow closely
  (lines sent shortly before a flush take effect after it). `--progress-poll-ms 100` asks
  for the position like VDR's progress display. A mock that started trick play at its send
  position made a correct client fail; a mock that stopped sending at the first frame made a
  fix pass that never triggered on the real VDR.
- **A progress poll in flight at a key leaked an old position** (xineliboutput, slow link,
  fixed 2026-12-23): the progress display's GETSTC was answered by a pushed line, the
  client's own answer to it left after the key and reached VDR after the flush, where VDR
  2.8's last mark polling took it and paused at the old picture (about 1 run in 4 of
  `mark jump (slow link)`). xineliboutput takes any `STC` line that arrives after its
  request (`cStcFuture`: `Reset()`, then the first `Set()`), and on a timeout (300 ms) VDR
  gets -1, so answers cannot simply be dropped. The client now times the round trip (CONFIG
  to the first reply) and holds the answer to a request that arrives within a round trip of
  a key while lines were pushed up to it: it goes out after the flush with the position
  after it (`Session::answered_by_push`). A request VDR sends after reading the key (Empty()
  asks before flushing) arrives only VDR's key handling, a few ms, later: in the mock both
  kinds came 36-41 ms after a key with a 40.7 ms round trip, so no threshold separates them.
  Answering one too many can freeze replay, holding one too many costs time: the threshold
  is a bit above the round trip, and one held answer goes out without a flush a round trip
  plus 100 ms after the key. 30 of 30 runs passed (3 of 12 failed before); the mark jump
  over the slow link now waits about 100 ms longer. Only a DISCARD counts as the flush: a
  stream the client reopens itself (after a still picture) releases nothing, and held
  answers are dropped 1 s after the key if no flush came. CLOCK has no such race. VDR runs key
  handling and the progress display in its main thread, one after the other; the mock does
  the same (`MockVdr.main`).
- **The mock speaks both servers**: `--ext` makes it the mpvfe plugin for the position
  (CLOCK reports, answers from them, no GETSTC). The checks were seen to fail with
  `--no-server-ext` and with a client that kept generation 0 after a flush (no current
  report in trick play; Play at the last mark never paused). The container bench is the
  reference for both plugins; the mock covers what a container cannot (live TV, slow links,
  timing on demand).
- **Stale generated media hides changes**: the integration test regenerates media when
  `gen_media.sh` changes.
- **Only one frontend may be connected for position/resume measurements** (see GETSTC above).
- **A real VDR runs in a container for tests** (`testbench/vdr/`): Debian 13 with Debian's
  VDR 2.6.9 or 2.8 from apt.vdr-portal.de (keyring `vdr-portal-archive-keyring.gpg`, sources
  `vdr-portal-trixie-stable.sources`), the xineliboutput server built from the Debian source
  package (2.3.0-2 from trixie for 2.6, 2.3.0-4 from experimental for 2.8, which carries the
  2.8 rebuild) with `./configure --disable-libxine --disable-x11 ...` so only the server
  plugin is built. In the deb-src entries `Signed-By` must name the same file apt already
  uses for Debian (`debian-archive-keyring.pgp`), else apt refuses "conflicting values".
  VDR's `-u vdr` fails in rootless podman (`cap_set_proc`); `setpriv --reuid=vdr` instead.
  `LANG=C.UTF-8`, else SVDRP returns titles in an 8-bit charset. Without DVB hardware the
  plugin (`--local=none --primary`) is the only device and replays work; live TV does not.
- **Generated recordings need PAT/PMT right before every video frame**, as VDR's recorder
  writes them: `vdr --genindex` starts each frame at the PAT, and ffmpeg's timed PAT/PMT
  falling in the middle of a PES left index entries whose bytes hold no PTS (VDR stores -1
  for them). ffmpeg: `-mpegts_flags +pat_pmt_at_frames`.
- **One fresh VDR per real-VDR check**: after `HITK Stop` VDR returns to the recordings menu
  with the last recording selected, and the next check's Ok replayed it (SD pictures in the
  HD check, 70 s ahead). Each check also removes the resume files before VDR starts.
- **Read VDR's replay progress from the bar, not from the digits**: in the default LCARS
  skin at 720x576 the played part is `cc99cc` and the rest `cccccc`; the bar spans about
  470 px, 0.26 s per pixel for a 2 min recording.
- **Timing based checks need margin and repeats**: run the integration test several times after
  timing related changes.
- **A stale descriptor shows itself once** (bench `data_reset`): the plugin kept the number of
  a data connection it had closed, and its thread ran on a full core. Resetting five
  connections in a row hid that: the second one got the same number, the plugin read the
  reset from it, closed the client, and all looked clean. A reset before the plugin has
  accepted the connection is refused (no peer address), so the check waits before it.
- **A test replay changes the recording's resume point** (and VDR remembers it); start test
  replays at an explicit position.
- **Without CLOCK a test cannot know which trick picture is on screen**: the newest one
  received is up to 3 pictures ahead with pacing, and with xineliboutput's unpaced queue up
  to the whole rest of the recording (FastRew from 1:40 had received the start within 1.5 s).
  For MPEG-2, xineliboutput sends `TRICKSPEED -12` without `Backwards`: the client plays the
  I-frames as a stream at 12x and logs no trick pictures at all. The resume checks compare
  with the last `CLOCK` line and are known failures with xineliboutput.
- **Unpaced, VDR 2.6.9 ends a low-bitrate replay early**: xineliboutput, SD at 1 Mbit/s
  played from 1:00 of a 2:00 recording: the remaining 7.5 MB fit into the plugin queue and
  the client buffer, VDR reached the end of the file within seconds, polled the position
  54000 times there, and ended replay (`DISCARD`, picture gone) with about a minute still
  buffered; the following Play restarted near the end. VDR 2.8.4 played to the end. Not seen
  with broadcast bitrates; radio recordings (a few hundred kbit/s) may be affected. The mpvfe
  plugin's PACE keeps VDR 3 s ahead, so it reaches the end only when the picture does.
- **The progress check needs the recording's true start PTS** (ffprobe `start_time`): "first
  status position minus the start offset" was 1.1 s off, as replay starts at the I-frame
  before the requested time.

- **The iptv plugin delivers the old channel for up to 2 s after a switch** (container,
  VDR 2.6, `livetv.sh`, 60 switches between the SD and HD channel every 3 s): the new
  channel's PAT/PMT came first, then the old channel's video under it (the H.264 decoder got
  MPEG-2 and the reverse), then VDR flushed again and the right data followed. A sender of
  the other channel that survived its switch caused most of it (13 of 78 streams, 6 after
  `livetv.sh` always stops it); the rest is about 88 KB left over in the UDP path, once
  1.9 s. Bench only: a DVB tuner does not deliver the old transponder. mpv then logs errors
  ("Cannot seek in this stream" at the end of a stream without a decodable picture), so the
  soak counts mpv's errors but fails only on the client's own.

- **Run one container bench at a time**: with the 2.6 and 2.8 benches in parallel (20 cores),
  `mixed_live` failed on both versions and plugins, its HD picture at 73 % of real time
  (vdr-mpvfe and vdr-fbfe decoding in software in each container); alone they pass. The
  client's CPU time is the same with 2 malloc arenas as with glibc's default (6.2-6.6 s of
  user time per 30 s of HD, mock).

## Debugging techniques that worked

- `--stream-dump` plus `ffprobe -show_entries frame=pts,pict_type` and `-count_frames` to tell
  whether pictures are decodable at all, offline and repeatable.
- The client's `-vv` trace: `trick picture N: pts orig -> fake` lines next to the `STC`
  replies show exactly what the client reported for which picture.
- mpv's own log through the client: "Enter buffering", "Requesting N threads", "Found 'mpeg' at
  score=25", "Cannot seek in this stream" each pointed straight at a cause.
- VDR's replay progress display (press Ok during trick play, `--osd-dump`) shows which position
  VDR derived from the STC; compare it with the client's `STC` replies.
- `tools/vdr_ptsindex.py` on the VDR machine reproduces VDR's frame list from a recording's
  `index` and `.ts` files (read-only) to check what VDR stores for each keyframe.
- Reading the server source (`dvbplayer.c`, plugin `frontend_svr.c`) settled questions that
  measurements alone could not.
