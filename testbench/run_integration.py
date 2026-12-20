#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
End-to-end test: runs vdr-mpvfe headless (null video/audio output) against
the mock server, drives it with scripted key presses and checks the result:

  * protocol handshake (CONTROL, DATA, INFO ARGBOSD RLE, CONFIG)
  * keys arrive as "KEY XKeySym ..." (vdr-sxfe compatible)
  * video decodes after start and after every channel switch
  * audio track switch is followed (VDR sends only the selected track)
  * the OSD menu is composed with the expected colors
  * channel switch latency (reported, checked against a generous limit)
  * trick play: fast forward and fast rewind show pictures, the position
    reported to the server (GETSTC) runs in the trick direction, and replay
    resumes where the trick play got to
  * fast rewind into the start of the recording: the client reports the
    first frame soon after the server stops sending, so replay continues
    at the start (VDR waits up to 3 s for it, then resumes elsewhere)
  * --passthrough: the E-AC3 track reaches the audio output as IEC 61937
    bursts (S/PDIF / HDMI bitstream), not decoded
  * --passthrough with fast forward/rewind: silent frames keep the audio
    output open through trick play (no close and reopen)
  * paused replay, keys 1 / 3: the still picture VDR sends is shown, and
    Play continues from there
  * replay with a last cut mark (VDR 2.8, "Pause at last mark"): key 9
    jumps to the mark (still picture), Play pauses there again with the
    mark's picture on screen
  * fullscreen on Xvfb: the mouse pointer is hidden after a second
  * Escape closes the client (as vdr-sxfe); with --no-hotkeys it goes to VDR

Usage: run_integration.py <vdr-mpvfe binary> [media dir]
"""

import ctypes.util
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))


CLIENT_LOG = None  # printed on failure (CI keeps no files)


def fail(msg):
    print("FAIL:", msg)
    if CLIENT_LOG and os.path.exists(CLIENT_LOG):
        lines = open(CLIENT_LOG, errors="replace").read().splitlines()
        print("--- last lines of %s" % CLIENT_LOG)
        print("\n".join(lines[-60:]))
    sys.exit(1)


def start_mock(media, work, name, extra=()):
    """Start a mock server; returns (process, port, event log path)."""
    port_file = os.path.join(work, name + ".port")
    mock_log = os.path.join(work, name + ".log")
    mock = subprocess.Popen([sys.executable, "-I", os.path.join(HERE, "mockvdr.py"),
                             os.path.join(media, "hd.ts"), os.path.join(media, "sd.ts"),
                             "--port", "0", "--port-file", port_file, "--log", mock_log,
                             "--quiet"] + list(extra), stderr=subprocess.DEVNULL)
    for _ in range(100):
        if os.path.exists(port_file) and open(port_file).read().strip():
            return mock, open(port_file).read().strip(), mock_log
        time.sleep(0.05)
    mock.kill()
    mock.wait()
    fail("mock server %s did not start" % name)


def check_rewind_to_start(client, media, work):
    """Fast rewind into the start: like VDR, the mock then polls GETSTC in a
    tight loop while the pictures it had read ahead trickle out, and plays
    on when the first frame is reported or the position has not moved for
    3 s. The client must report the newest picture it got, not the one
    mpv shows (it is several pictures behind while data trickles in)."""
    mock, port, mock_log = start_mock(media, work, "rewind-start")
    try:
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, "rewind-start-client.log")
        with open(CLIENT_LOG, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "-vv", "--no-reconnect", "--exit-after", "16",
                                  "--script-keys", "sleep:8000,REWIND,sleep:7000"]
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
    finally:
        mock.terminate()
        mock.wait()
    if rc != 0:
        fail("rewind to start: client exit code %d" % rc)
    events = [json.loads(l) for l in open(mock_log)]
    eof = [e for e in events if e["ev"] == "rewind_eof"]
    play = [e for e in events if e["ev"] == "rewind_eof_play"]
    resume = [e for e in events if e["ev"] == "resume"]
    if not eof:
        fail("rewind to start: the rewind did not reach the start")
    if not eof[0]["pending"]:
        fail("rewind to start: no pictures left to trickle out, the test proves nothing")
    if not play:
        fail("rewind to start: replay did not continue")
    p = play[0]
    waited = p["t"] - eof[0]["t"]
    if p["idx"] != p["newest"]:
        fail("rewind to start: VDR played on at keyframe %s after %.1f s (%s), although "
             "keyframe %s had been sent" % (p["idx"], waited, p["reason"], p["newest"]))
    if waited > 4.5:
        fail("rewind to start: VDR played on only after %.1f s" % waited)
    print("rewind to start: played on after %.2f s (%s) at keyframe %s, resumed at pts %s" %
          (waited, p["reason"], p["idx"], resume[0]["pts"] if resume else None))


def check_last_mark_slow_link(client, media, work):
    """VDR 2.8 with "Pause at last mark" asks for the position once per frame
    from reading the last mark's frame until it is shown. Over a link with
    40 ms round trip time that halves the replay speed, unless the client
    answers ahead of time (vdr-portal.de thread 137590, 2026-11)."""
    mock, port, mock_log = start_mock(media, work, "last-mark",
                                      ["--rtt-ms", "40", "--last-mark", "12"])
    try:
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, "last-mark-client.log")
        with open(CLIENT_LOG, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "-vv", "--no-reconnect", "--exit-after", "24"]
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
    finally:
        mock.terminate()
        mock.wait()
    if rc != 0:
        fail("last mark: client exit code %d" % rc)
    events = [json.loads(l) for l in open(mock_log)]
    armed = [e for e in events if e["ev"] == "mark_armed"]
    pause = [e for e in events if e["ev"] == "last_mark_pause"]
    if not armed:
        fail("last mark: the mark was never read")
    if not pause:
        fail("last mark: replay never reached the mark")
    p = pause[0]
    if p["rate"] < 0.85:
        fail("last mark: replay ran at %.0f %% of real time while VDR polled the position "
             "(%d polls in %.1f s for %.1f s of video)" %
             (100 * p["rate"], p["polls"], p["elapsed"], armed[0]["media_s"]))
    print("last mark over a 40 ms link: %.1f s of video in %.1f s, %d polls, %.0f %% speed" %
          (armed[0]["media_s"], p["elapsed"], p["polls"], 100 * p["rate"]))


def check_passthrough(client, media, work):
    """--passthrough=eac3: mpv must hand the E-AC3 track undecoded to the
    audio output. The pcm output writes what a receiver would get: IEC 61937
    bursts, each starting with the sync words Pa=0xF872 Pb=0x4E1F and a
    burst-info word whose low 5 bits give the data type (21 = E-AC3)."""
    mock, port, mock_log = start_mock(media, work, "passthrough")
    wav = os.path.join(work, "passthrough.wav")
    if os.path.exists(wav):
        os.unlink(wav)
    try:
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, "passthrough-client.log")
        with open(CLIENT_LOG, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=pcm",
                                  "-o", "ao-pcm-file=" + wav, "--passthrough=eac3",
                                  # the pcm output is not timed: streaming
                                  # silence would write it as fast as it can
                                  "-o", "audio-stream-silence=no",
                                  "-vv", "--no-reconnect", "--exit-after", "5"]
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
    finally:
        mock.terminate()
        mock.wait()
    if rc != 0:
        fail("passthrough: client exit code %d" % rc)
    data = open(wav, "rb").read() if os.path.exists(wav) else b""
    bursts = [m.start() for m in re.finditer(re.escape(b"\x72\xf8\x1f\x4e"), data)]
    types = {data[p + 4] & 0x1f for p in bursts if p + 5 < len(data)}
    if len(bursts) < 50 or types != {21}:
        fail("passthrough: %d bytes of audio, %d IEC 61937 bursts, data types %s "
             "(want E-AC3 bursts, type 21)" % (len(data), len(bursts), sorted(types)))
    print("passthrough: ok (%d E-AC3 bursts)" % len(bursts))


def check_passthrough_trick(client, media, work):
    """--passthrough, fast forward and rewind: VDR sends no audio in I-frame
    trick play, and mpv closes its audio output when the track is switched
    off. Reopening a passthrough output right afterwards stalls on PipeWire
    (lessons.md), so the client fills trick play with silent frames of the
    track's codec: the audio output must be opened once and stay open, and
    trick play must still show pictures."""
    mock, port, mock_log = start_mock(media, work, "passthrough-trick")
    try:
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, "passthrough-trick-client.log")
        with open(CLIENT_LOG, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "--passthrough=eac3", "-vv", "--no-reconnect",
                                  "--exit-after", "15", "--script-keys",
                                  "sleep:2500,FORWARD,sleep:2500,PLAY,sleep:2000,"
                                  "REWIND,sleep:2500,PLAY,sleep:2000"]
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
    finally:
        mock.terminate()
        mock.wait()
    if rc != 0:
        fail("passthrough trick play: client exit code %d" % rc)
    lines = open(CLIENT_LOG, errors="replace").read().splitlines()
    opened = [l for l in lines if "AO: [" in l]
    if not opened or "spdif-eac3" not in opened[0]:
        fail("passthrough trick play: no E-AC3 passthrough output: %s" % opened[:1])
    if len(opened) != 1:
        fail("passthrough trick play: audio output opened %d times (closed for trick "
             "play and reopened)" % len(opened))
    keys = [l for l in lines if re.search(r"\] key (FORWARD|REWIND)", l)]
    pictures = [l for l in lines if "trick picture" in l]
    if len(keys) != 2 or len(pictures) < 4:
        fail("passthrough trick play: %d trick keys, %d trick pictures" %
             (len(keys), len(pictures)))
    # playback goes on after the last PLAY
    pos = [float(m.group(1)) for l in lines[[i for i, l in enumerate(lines)
                                             if "key PLAY" in l][-1]:]
           for m in [re.search(r"status: pos ([-0-9.]+)", l)] if m]
    if len(pos) < 2 or pos[-1] - max(pos[0], 0) < 1:
        fail("passthrough trick play: replay did not continue after PLAY: %s" % pos)
    print("passthrough trick play: ok (%d trick pictures, one audio output)" % len(pictures))


def check_escape(client, media, work, hotkeys):
    """Escape quits the client; with --no-hotkeys it is sent to VDR instead."""
    name = "esc" if hotkeys else "esc-nohotkeys"
    mock, port, mock_log = start_mock(media, work, name)
    extra = [] if hotkeys else ["--no-hotkeys"]
    try:
        t0 = time.time()
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, name + "-client.log")
        with open(CLIENT_LOG, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "-v", "--no-reconnect", "--exit-after", "12",
                                  "--script-keys", "sleep:500,ESC"] + extra
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
        took = time.time() - t0
    finally:
        mock.terminate()
        mock.wait()
    events = [json.loads(l) for l in open(mock_log)]
    keys = [e["line"] for e in events if e["ev"] == "recv" and e["line"].startswith("KEY ")]
    if rc != 0:
        fail("%s: client exit code %d" % (name, rc))
    # a client that never connected also exits quickly with no keys sent
    if not any(e["ev"] == "data" for e in events):
        fail("%s: client did not connect" % name)
    if took < 1.5:  # the scripted keys start 1.5 s after the client
        fail("%s: client exited before Escape was pressed (%.1f s)" % (name, took))
    if hotkeys:
        if took > 8:
            fail("Escape did not close the client (ran %.1f s)" % took)
        if keys:
            fail("Escape was sent to the server: %s" % keys)
    else:
        if took < 11:
            fail("Escape closed the client despite --no-hotkeys")
        if keys != ["KEY XKeySym Escape"]:
            fail("--no-hotkeys: Escape not sent to the server: %s" % keys)
    print("%s: ok (%.1f s)" % (name, took))


def check_still_skip(client, media, work):
    """Paused replay, keys 1 / 3: VDR jumps and shows a single still
    picture (STILL 1, the picture three times, FLUSH). The client must show
    it (and report its position), then play on from there with Play."""
    mock, port, mock_log = start_mock(media, work, "still", ["--replay", "--skip", "5"])
    try:
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, "still-client.log")
        with open(CLIENT_LOG, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "-vv", "--no-reconnect", "--exit-after", "21",
                                  "--script-keys",
                                  "sleep:6000,p,sleep:800,1,sleep:2500,1,sleep:2500,3,"
                                  "sleep:2500,PLAY,sleep:2500"]
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
    finally:
        mock.terminate()
        mock.wait()
    if rc != 0:
        fail("still: client exit code %d" % rc)
    events = [json.loads(l) for l in open(mock_log)]
    shown = [e for e in events if e["ev"] == "still_shown"]
    if len(shown) != 3:
        fail("still: %d still pictures, expected 3" % len(shown))
    for e in shown:
        if e["stc"] is None or abs(e["stc"] - e["pts"]) > 3600:
            fail("still: picture at pts %d not shown (client reports %s)" % (e["pts"], e["stc"]))
    if not any(e["ev"] == "play" for e in events):
        fail("still: Play not handled")
    lines = open(CLIENT_LOG, errors="replace").read().splitlines()
    after = lines[[i for i, l in enumerate(lines) if "key PLAY" in l][-1]:]
    pos = [float(m.group(1)) for l in after for m in [re.search(r"status: pos ([-0-9.]+)", l)] if m]
    if len(pos) < 2 or pos[-1] < 1 or pos[-1] - max(pos[0], 0) < 1:
        fail("still: replay did not continue after Play: %s" % pos)
    print("still: ok (3 still pictures shown, replay continued at %.1f s)" % pos[-1])


def check_replay_buffer(client, media, work):
    """Replay is paced by the client's buffers only, and VDR finds the
    position the client reports in a list of the last 1024 frames it handed
    out (cPtsIndex). With more than that between VDR and the screen, every
    jump starts at the oldest frame in the list instead of the picture shown:
    on a real VDR 2.8.4 with a 720p50 recording at 3 Mbit/s Yellow (+60 s)
    jumped 76 s and rewind began 12 s ahead (2026-12-20). The test channel is
    too short for 1024 frames, so the list (512 frames, 10 s) and the
    server's own buffering are about half of the real ones."""
    mock, port, mock_log = start_mock(media, work, "replay-buffer",
                                      ["--replay", "--skip", "2", "--read-ahead", "18",
                                       "--pts-index", "512"])
    try:
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, "replay-buffer-client.log")
        with open(CLIENT_LOG, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "-vv", "--no-reconnect", "--exit-after", "10",
                                  "--script-keys", "sleep:1000,F3,sleep:4000,F2,sleep:2000"]
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
    finally:
        mock.terminate()
        mock.wait()
    if rc != 0:
        fail("replay buffer: client exit code %d" % rc)
    skips = [e for e in (json.loads(l) for l in open(mock_log)) if e["ev"] == "skip"]
    if [e["key"] for e in skips] != ["Yellow", "Green"]:
        fail("replay buffer: jumps not handled: %s" % skips)
    e = skips[1]
    if e["stc"] is None or e["stc"] < skips[0]["to_pts"] + 2 * 90000:
        fail("replay buffer: no replay after the first jump (position %s)" % e["stc"])
    off = (e["from_pts"] - e["stc"]) / 90000.0
    if abs(off) > 1.1:  # keyframes are 1 s apart
        fail("replay buffer: VDR started the jump %.1f s away from the picture shown" % off)
    print("replay buffer: ok (jump started %.2f s from the picture shown)" % off)


def check_mark_jump_last_mark(client, media, work, slow=False):
    """VDR 2.8 with "Pause at last mark": key 9 jumps to the last cut mark
    and shows a still picture there. Play sends the mark's frame again,
    then asks for the position on every frame and pauses once the picture
    at the mark is reported. The client must report a position before that
    picture until it shows it: with the old one (the still picture, the same
    frame) VDR paused at once and the screen stayed black (vdr-portal.de
    thread 137622, 2026-12). The mock delivers data 40 ms behind the control
    lines, as the plugin does: the position request after Play comes before
    the new frame.

    `slow`: a 40 ms round trip with the progress display shown (position
    polled every 100 ms). The client sends its position unasked after each
    request; lines still showing the still picture were in flight when VDR
    flushed for Play, and the plugin took one as the answer after the flush
    (real VDR 2.8.4 behind a delaying proxy, 2026-12-20)."""
    name = "mark-jump-slow" if slow else "mark-jump"
    extra = ["--rtt-ms", "40", "--progress-poll-ms", "100"] if slow else []
    mock, port, mock_log = start_mock(media, work, name,
                                      ["--replay", "--last-mark", "14", "--data-lag-ms", "40"]
                                      + extra)
    what = "mark jump" + (" (slow link)" if slow else "")
    try:
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, name + "-client.log")
        with open(CLIENT_LOG, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "-vv", "--no-reconnect", "--exit-after", "15",
                                  "--script-keys", "sleep:4000,9,sleep:3000,PLAY,sleep:6000"]
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
    finally:
        mock.terminate()
        mock.wait()
    if rc != 0:
        fail(what + ": client exit code %d" % rc)
    events = [json.loads(l) for l in open(mock_log)]
    jump = [e for e in events if e["ev"] == "mark_jump"]
    if not jump:
        fail(what + ": key 9 did not jump to the mark")
    mark = jump[0]["to_pts"]
    shown = [e for e in events if e["ev"] == "still_shown"]
    if not shown or shown[0]["stc"] is None or abs(shown[0]["stc"] - mark) > 3600:
        fail(what + ": still picture at the mark not shown: %s" % shown)
    if not any(e["ev"] == "play" for e in events):
        fail(what + ": Play not handled")
    pause = [e for e in events if e["ev"] == "last_mark_pause"]
    if not pause:
        fail(what + ": replay did not pause at the last mark after Play")
    lines = open(CLIENT_LOG, errors="replace").read().splitlines()
    after = lines[[i for i, l in enumerate(lines) if "key PLAY" in l][-1]:]
    pos = [float(m.group(1)) for l in after for m in [re.search(r"status: pos ([-0-9.]+)", l)] if m]
    if not pos or abs(pos[-1] - mark / 90000.0) > 1:
        fail(what + ": after Play, paused at the last mark, the picture at the mark "
             "(%.2f s) is not shown: positions %s" % (mark / 90000.0, pos))
    print(what + ": ok (still at the last mark, Play paused there with the picture "
          "shown, %d polls)" % pause[0]["polls"])


def check_cursor_hidden(client, media, work):
    """Fullscreen on an X server (Xvfb): the mouse pointer disappears after
    cursor-autohide (1 s) like in mpv. Skipped without Xvfb."""
    if not shutil.which("xvfb-run") or not ctypes.util.find_library("Xfixes"):
        print("cursor: skipped (needs xvfb-run and libXfixes)")
        return
    mock, port, mock_log = start_mock(media, work, "cursor")
    try:
        global CLIENT_LOG
        CLIENT_LOG = os.path.join(work, "cursor-client.log")
        script = ('%s 127.0.0.1:%s --vo=x11 --ao=null --fullscreen -v --no-reconnect '
                  '--exit-after 7 %s > %s 2>&1 & sleep 2.5; %s -I %s 2.5; wait' %
                  (client, port, os.environ.get("VDRFE_ARGS", ""), CLIENT_LOG,
                   sys.executable, os.path.join(HERE, "x11_cursor.py")))
        out = subprocess.run(["xvfb-run", "-a", "-s", "-screen 0 800x600x24",
                              "sh", "-c", script], capture_output=True, text=True,
                             timeout=60).stdout
    finally:
        mock.terminate()
        mock.wait()
    m = re.search(r"window 0x([0-9a-f]+) cursor .* visible pixels (\d+)", out)
    if not m or m.group(1) == "0":
        fail("cursor: no client window under the pointer: %r" % out)
    if int(m.group(2)) != 0:
        fail("cursor: the mouse pointer stays visible over the fullscreen window (%s)"
             % out.strip())
    print("cursor: ok (hidden after cursor-autohide)")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    client = os.path.abspath(sys.argv[1])
    work = tempfile.mkdtemp(prefix="vdrfe-it-")
    media = sys.argv[2] if len(sys.argv) > 2 else os.path.join(work, "media")
    # regenerate when the generator (or the length) changed
    gen = os.path.join(HERE, "gen_media.sh")
    with open(gen, "rb") as f:
        stamp = hashlib.sha256(f.read() + b"30").hexdigest()
    stamp_file = os.path.join(media, ".stamp")
    try:
        with open(stamp_file) as f:
            fresh = f.read().strip() == stamp
    except OSError:
        fresh = False
    if not fresh or not os.path.exists(os.path.join(media, "hd.ts")):
        subprocess.check_call([gen, media, "30"], stdout=subprocess.DEVNULL)
        with open(stamp_file, "w") as f:
            f.write(stamp)
    osd_dir = os.path.join(work, "osd")
    os.makedirs(osd_dir)
    client_log = os.path.join(work, "client.log")
    global CLIENT_LOG
    CLIENT_LOG = client_log

    mock, port, mock_log = start_mock(media, work, "mock")
    try:
        # BackSpace for Back: Escape closes the client (as vdr-sxfe)
        keys = ("m,DOWN,ENTER,sleep:3000,PGUP,sleep:3000,a,sleep:2000,BS,sleep:1500,"
                "FORWARD,sleep:2500,PLAY,sleep:2500,REWIND,sleep:2500,PLAY,sleep:2000")
        with open(client_log, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "-vv", "--no-reconnect", "--exit-after", "25",
                                  "--osd-dump", osd_dir, "--script-keys", keys]
                                 + os.environ.get("VDRFE_ARGS", "").split(),
                                 stdout=log, stderr=subprocess.STDOUT, timeout=60)
    finally:
        mock.terminate()
        mock.wait()

    events = [json.loads(l) for l in open(mock_log)]
    lines = [e["line"] for e in events if e["ev"] == "recv"]
    text = open(client_log).read()
    print("work dir:", work)
    if rc != 0:
        fail("client exit code %d" % rc)

    # --- handshake
    if not any(e["ev"] == "data" for e in events):
        fail("no data connection")
    for need in ("INFO ARGBOSD RLE", "CONFIG", "CLOSE"):
        if need not in lines:
            fail("server did not receive %r" % need)
    # --- keys
    got_keys = [l for l in lines if l.startswith("KEY ")]
    want = ["KEY XKeySym m", "KEY XKeySym Down", "KEY XKeySym Return", "KEY XKeySym Prior",
            "KEY XKeySym a", "KEY XKeySym BackSpace", "KEY XKeySym XF86AudioForward",
            "KEY XKeySym XF86AudioPlay", "KEY XKeySym XF86AudioRewind",
            "KEY XKeySym XF86AudioPlay"]
    if got_keys != want:
        fail("keys: got %s, want %s" % (got_keys, want))
    # --- channels
    chans = [e["name"] for e in events if e["ev"] == "channel"]
    if chans != ["SD", "HD"]:
        fail("channel switches: %s" % chans)

    # --- video after start and after each restart
    ts = []
    for m in re.finditer(r"^(\d\d):(\d\d):(\d\d)\.(\d{3}) \[\w+\] (.*)$", text, re.M):
        t = int(m[1]) * 3600 + int(m[2]) * 60 + int(m[3]) + int(m[4]) / 1000
        ts.append((t, m[5]))
    restarts = [t for t, msg in ts if msg.startswith("stream restart")]
    shown = [t for t, msg in ts if "first video frame after restart shown" in msg]
    latencies = []
    for r in restarts[1:3]:  # the two channel switches
        after = [s for s in shown if s >= r]
        if not after:
            fail("no video after stream restart at %.3f" % r)
        latencies.append(after[0] - r)
    if "VO: [null] 720x576" not in text or "VO: [null] 1280x720" not in text:
        fail("expected both SD and HD video output")
    print("channel switch latency: %s" % ", ".join("%.2f s" % l for l in latencies))
    if max(latencies) > 3.0:
        fail("channel switch too slow")

    # --- audio track switch (mock forwards pid 0x102 after 'a')
    if "selecting audio track 2 (pid 258)" not in text:
        fail("audio track switch to pid 258 not followed")

    # --- OSD
    dumps = sorted(os.listdir(osd_dir))
    if not dumps:
        fail("no OSD output")
    try:
        from PIL import Image
        im = Image.open(os.path.join(osd_dir, dumps[0])).convert("RGB")
        r, g, b = im.getpixel((390, 130))  # menu title bar, drawn orange (200,140,0)
        if not (abs(r - 200) < 8 and abs(g - 140) < 8 and b < 8):
            fail("unexpected OSD title color %s" % ((r, g, b),))
        if im.size != (1280, 720):
            fail("OSD size %s" % (im.size,))
    except ImportError:
        print("(Pillow missing, OSD pixels not checked)")

    # --- trick play
    tricks = [e for e in events if e["ev"] == "trick"]
    resumes = [e for e in events if e["ev"] == "resume"]
    if [e["direction"] for e in tricks] != [1, -1] or len(resumes) != 2:
        fail("trick play events: %s / %s" % (tricks, resumes))
    for trick, resume in zip(tricks, resumes):
        name = "fast forward" if trick["direction"] > 0 else "fast rewind"
        stcs = [e["value"] for e in events if e["ev"] == "stc" and
                trick["t"] < e["t"] < resume["t"] and e["value"] is not None and
                e["value"] > 0]
        if stcs and abs(stcs[0] - trick["pts"]) > 90000:
            fail("%s: first reported position %d is not the trick start %d" %
                 (name, stcs[0], trick["pts"]))
        moved = (stcs[-1] - stcs[0]) * trick["direction"] if len(stcs) >= 2 else 0
        print("%s: %d position reports, moved %.1f s, resumed %+.1f s from start" %
              (name, len(stcs), moved / 90000.0,
               (resume["pts"] - trick["pts"]) / 90000.0))
        # the mock sends 4 I-frames (1 s apart) per second for 2.5 s
        if moved < 3 * 90000:
            fail("%s: reported position did not follow the pictures: %s" % (name, stcs[:8]))
        if (resume["pts"] - trick["pts"]) * trick["direction"] < 3 * 90000:
            fail("%s: replay did not resume where trick play got to" % name)
    # after a flush the client keeps reporting its last position until the
    # next picture is shown; 0 would make VDR jump to the start
    zeros = [e for e in events if e["ev"] == "stc" and e["value"] == 0]
    if zeros:
        fail("client reported position 0 %d times" % len(zeros))
    # pictures were shown during each trick play
    for key in ("FastFwd", "FastRew"):
        tk = [t for t, msg in ts if msg.startswith("key ") and "-> " in msg and
              msg.split()[1] in ("FORWARD", "REWIND") and
              (key == "FastFwd") == (msg.split()[1] == "FORWARD")]
        nxt = [t for t, msg in ts if msg.startswith("key PLAY") and tk and t > tk[0]]
        if not tk or not nxt or not [t for t in shown if tk[0] < t < nxt[0]]:
            fail("no picture shown during %s" % key)

    errors = [msg for t, msg in ts if msg.startswith("connection lost") or
              "protocol error" in msg or "decode failed" in msg]
    if errors:
        fail("errors in client log: %s" % errors[:3])
    # --- Escape
    check_rewind_to_start(client, media, work)
    check_last_mark_slow_link(client, media, work)
    check_passthrough(client, media, work)
    check_passthrough_trick(client, media, work)
    check_still_skip(client, media, work)
    check_replay_buffer(client, media, work)
    check_mark_jump_last_mark(client, media, work)
    check_mark_jump_last_mark(client, media, work, slow=True)
    check_cursor_hidden(client, media, work)
    check_escape(client, media, work, hotkeys=True)
    check_escape(client, media, work, hotkeys=False)

    print("PASS")


if __name__ == "__main__":
    main()
