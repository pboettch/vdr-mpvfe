#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""End-to-end tests against a real VDR with the xineliboutput plugin.

Runs inside the test container (testbench/vdr/Containerfile), started by
testbench/vdr/run.sh: generates recordings, starts a headless VDR, plays
them with the headless client and checks what the client shows and what
VDR's progress display says. Live TV comes from the iptv plugin
(testbench/vdr/livetv.sh, channels 2 SD and 3 HD); vdr-fbfe (headless,
the protocol code of vdr-sxfe) checks compatibility with xine frontends,
alone and next to vdr-mpvfe.

    run_vdr_tests.py CLIENT WORKDIR [check ...]

VDRFE_PLUGIN=mpvfe tests against this repository's plugin instead of
xineliboutput. Checks listed in KNOWN fail today for reasons on the server
side; they are reported but do not fail the run (set VDRFE_STRICT=1 to make
them).
"""
import glob
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from datetime import datetime

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "vdr"))
import svdrp  # noqa: E402

PLUGIN = os.environ.get("VDRFE_PLUGIN", "xineliboutput")

# plugin -> check name -> why it fails today; "check@2.8" only with that VDR
# version
KNOWN_BY_PLUGIN = {"xineliboutput": {
    "progress_sd": "VDR keeps the PTS of only 1024 frames (cPtsIndex); this 1 Mbit/s "
                   "recording has 4.9 MB of them, less than the plugin queue, sockets and "
                   "client buffer hold, so VDR shows its oldest frame, far ahead "
                   "(docs/lessons.md, docs/server-plugin.md PACE)",
    "progress_hd": "same 1024-frame limit: 50 fps at 4 Mbit/s are 20 s and 10 MB "
                   "(passes with a 2 MiB client buffer)",
    "fastfwd_sd": "for MPEG-2 the plugin sends TRICKSPEED -12 without Backwards: the client "
                  "plays the I-frames as a stream at 12x, there is no picture to compare with",
    "fastfwd_hd": "not paced: VDR sends trick pictures far ahead of the one shown, and "
                  "without CLOCK the check only knows the newest one received",
    "fastrew_hd@2.8": "not paced: VDR sends trick pictures far ahead of the one shown (down to "
                  "the start of the recording), and without CLOCK the check only knows "
                  "the newest one received",
    "mixed_fastfwd_hd": "as fastfwd_hd",
    "live_switch@2.8": "VDR 2.8 sends PAT/PMT once while attaching the transfer, the plugin "
                       "drops them on the channel switch: the client waits for the next "
                       "ones (docs/lessons.md)",
    "mixed_live@2.8": "as live_switch@2.8",
    "pes_progress": "as progress_sd (the same recording as PES)",
    "pes_fastfwd": "as fastfwd_sd (the same recording as PES)",
    "clock_client": "xineliboutput has no --clock-client: the first answer wins",
    "frozen_clock_hd": "not checked: the check is for the mpvfe plugin's closing of a frozen "
                       "client",
    "frozen_other_hd": "as frozen_clock_hd",
    "frozen_paused_hd": "as frozen_clock_hd",
    "osd_palette_join": "as frozen_clock_hd",
    "stuck_clock_hd": "not checked: the check is for the mpvfe plugin's handling of a clock "
                      "client that shows no picture",
    "data_reset": "not checked: a fault of the mpvfe plugin",
    "idle_connections": "not checked: as data_reset",
    "remote_names": "not checked: as data_reset",
    "still_skip_sd": "as progress_sd: VDR skips from the frame it takes as shown, far ahead",
    "still_skip_hd": "as progress_hd: VDR skips from the frame it takes as shown, ahead",
    "jump_hd": "as progress_hd: VDR jumps from the frame it takes as shown, ahead",
    "skip_edited_sd@2.6": "VDR 2.6 with this plugin hands out too little data after the cut: the "
                          "client runs dry 7 s later, for about 2.5 s",
    "join_paused_hd": "not paced: VDR reads about 20 s ahead of the picture shown, and a "
                      "client joining the paused replay goes on from there",
    "fastfwd_fields": "not paced, about 150 trick pictures a second: some come without their "
                      "first PES (\"non-existing PPS\"); not investigated (xineliboutput only)",
    "osd_reconnect": "a true color OSD is re-sent only where VDR marked it dirty, usually "
                     "nowhere: the client connecting later misses the menu (docs/lessons.md)",
}, "mpvfe": {}}
KNOWN = KNOWN_BY_PLUGIN[PLUGIN]
VDR_VERSION = ""  # "2.6", "2.8"


def known(check):
    """Why `check` fails today with this plugin and VDR version, or None."""
    return KNOWN.get(check + "@" + VDR_VERSION) or KNOWN.get(check)

failures = []
known_failures = []


def fail(check, msg):
    if known(check) and os.environ.get("VDRFE_STRICT") != "1":
        print("%s: KNOWN FAILURE: %s\n    (%s)" % (check, msg, known(check)))
        known_failures.append(check)
    else:
        print("%s: FAIL: %s" % (check, msg))
        failures.append(check)


def ok(check, msg):
    print("%s: ok (%s)" % (check, msg))
    if known(check):
        print("    %s passes now: remove it from KNOWN" % check)


def recordings():
    """SVDRP number of each recording by title."""
    (code, lines), = svdrp.command(["LSTR"])
    out = {}
    for l in lines:
        m = re.match(r"(\d+) .* (\S+)$", l)
        if m:
            out[m.group(2)] = int(m.group(1))
    return out


def run_client(client, work, name, keys, secs, extra=()):
    log = os.path.join(work, name + ".log")
    osd = os.path.join(work, name + "-osd")
    os.makedirs(osd, exist_ok=True)
    for f in glob.glob(os.path.join(osd, "*.ppm")):
        os.remove(f)
    p = subprocess.Popen([client, "127.0.0.1", "-vv", "--vo=null", "--ao=null", "--keys=vdr",
                          "--no-reconnect", "--exit-after", str(secs), "--osd-dump", osd,
                          "--script-keys", keys] + list(extra),
                         stdout=open(log, "w"), stderr=subprocess.STDOUT)
    return p, log, osd


def status_positions(log, since=0.0):
    """[(epoch seconds, pos)] from the client's status lines (mpv reports
    0 before the first picture)."""
    day = datetime.now().strftime("%Y-%m-%d ")
    out = []
    for l in open(log, errors="replace"):
        m = re.match(r"(\d\d:\d\d:\d\d\.\d+) \[debug\] status: pos ([-0-9.]+)", l)
        if m and float(m.group(2)) > 0:
            t = datetime.strptime(day + m.group(1), "%Y-%m-%d %H:%M:%S.%f").timestamp()
            if t >= since:
                out.append((t, float(m.group(2))))
    return out


def pos_at(positions, t):
    """Client position at time t, interpolated from the status lines."""
    for (t0, p0), (t1, p1) in zip(positions, positions[1:]):
        if t0 <= t <= t1:
            return p0 + (p1 - p0) * (t - t0) / (t1 - t0) if t1 > t0 else p0
    return None


def progress_fraction(path):
    """Played fraction of the replay progress bar (VDR's default LCARS skin,
    720x576 OSD: played part cc99cc, rest cccccc), or None."""
    im = Image.open(path).convert("RGB")
    w, h = im.size
    for y in range(h // 2, h):
        row = [im.getpixel((x, y)) for x in range(w)]
        lit = [x for x, c in enumerate(row) if c in ((0xcc, 0x99, 0xcc), (0xcc, 0xcc, 0xcc))]
        if len(lit) < w // 2:
            continue
        left, right = lit[0], lit[-1]
        played = [x for x in lit if row[x] == (0xcc, 0x99, 0xcc)]
        return ((played[-1] - left + 1) if played else 0) / (right - left + 1)
    return None


def start_pts(work, rec):
    """PTS (seconds) of the first video frame of a generated recording."""
    ts = glob.glob(os.path.join(work, "video", rec, "*.rec", "00001.ts"))
    pes = glob.glob(os.path.join(work, "video", rec, "*.rec", "001.vdr"))
    fmt = ["-f", "mpeg"] if pes else []  # PES recording (VDR < 1.7)
    out = subprocess.run(["ffprobe", "-v", "error"] + fmt + ["-select_streams", "v:0",
                          "-show_entries", "stream=start_time", "-of", "csv=p=0",
                          (ts or pes)[0]],
                         capture_output=True, text=True).stdout
    return float(out.replace(",", " ").split()[0])


def check_replay_progress(client, work, rec, check, length):
    """Replay from 0:00:10 with the progress display shown: the client's
    picture moves on in real time, and VDR's progress bar shows the
    picture's position (within 2 s)."""
    n = recordings()[rec]
    p, log, osd = run_client(client, work, check, "sleep:5000,ENTER,sleep:12000", 18)
    time.sleep(2)
    t_play = time.time()
    svdrp.command(["PLAY %d 0:00:10" % n])
    p.wait()
    svdrp.command(["HITK Stop"])
    pos = status_positions(log, since=t_play + 0.5)
    if len(pos) < 5:
        return fail(check, "no picture: %s" % pos)
    moved = pos[-1][1] - pos[0][1]
    took = pos[-1][0] - pos[0][0]
    if abs(moved - took) > 1.5:
        return fail(check, "picture moved %.1f s in %.1f s" % (moved, took))
    pts0 = start_pts(work, rec)  # position 0:00:00 of the recording
    errors = []
    for f in sorted(glob.glob(os.path.join(osd, "*.ppm"))):
        t = os.path.getmtime(f)
        if t > pos[-1][0] - 1.0:
            continue  # the client is shutting down: it no longer reports
        frac = progress_fraction(f)
        cur = pos_at(pos, t)
        if frac is None or cur is None:
            continue
        errors.append(frac * length - (cur - pts0))
    if not errors:
        return fail(check, "no progress display seen")
    worst = max(errors, key=abs)
    if abs(worst) > 2.5:
        return fail(check, "progress display off by up to %+.1f s (%d displays)"
                    % (worst, len(errors)))
    ok(check, "picture in real time, progress display within %+.1f s" % worst)


def check_radio(client, work):
    """Replay of a recording without video (20 min, 28 MB, more than all
    buffers hold): sound in real time, the client still connected at the
    end, and with mpvfe nothing dropped and VDR's read-ahead bounded by the
    buffers (plugin queue, sockets, 8 MiB client buffer). Without flow
    control VDR handed out the whole file within 30 s, the plugin dropped
    what did not fit, and replay ended."""
    n = recordings()["Radio"]
    p, log, osd = run_client(client, work, "radio", "sleep:1000", 42)
    time.sleep(2)
    t_play = time.time()
    svdrp.command(["PLAY %d 0:00:10" % n])
    rc = p.wait()
    stat = svdrp.command(["PLUG mpvfe STAT"])[0][1] if PLUGIN == "mpvfe" else []
    svdrp.command(["HITK Stop"])
    if rc != 0:
        lost = [m.group(0) for t, m in log_time(log, r"connection lost.*")]
        return fail("radio", "client exited with %d: %s" % (rc, lost[-1:]))
    pos = status_positions(log, since=t_play + 1.0)
    if len(pos) < 5:
        return fail("radio", "no sound: %s" % pos[:3])
    moved, took = pos[-1][1] - pos[0][1], pos[-1][0] - pos[0][0]
    if abs(moved - took) > 1.5:
        return fail("radio", "sound moved %.1f s in %.1f s" % (moved, took))
    if stat:
        m = re.search(r"stream (\d+) bytes, \d+ writes, dropped (\d+) bytes", stat[0])
        if not m:
            return fail("radio", "unexpected STAT answer: %s" % stat)
        sent, dropped = int(m.group(1)), int(m.group(2))
        if dropped or sent > 24e6:
            return fail("radio", "VDR handed out %.1f MB, %.1f MB dropped"
                        % (sent / 1e6, dropped / 1e6))
        return ok("radio", "sound in real time for %.0f s, %.1f MB handed out, nothing dropped"
                  % (took, sent / 1e6))
    ok("radio", "sound in real time for %.0f s, still connected" % took)


def check_radio_pause(client, work):
    """A radio replay paused for 15 s, then played on: the client stays
    connected. Without video there is no PACE, the buffers fill, and paused
    the client takes nothing: the mpvfe plugin took it for frozen and
    closed it after 10 s (the same happened playing, in CI: with full
    buffers TCP moved nothing for 10 s)."""
    n = recordings()["Radio"]
    p, log, osd = run_client(client, work, "radio_pause",
                             "sleep:9000,PAUSE,sleep:15000,PLAY,sleep:8000", 36)
    time.sleep(2)
    svdrp.command(["PLAY %d 0:00:10" % n])
    rc = p.wait()
    svdrp.command(["HITK Stop"])
    if rc != 0:
        lost = [m.group(0) for t, m in log_time(log, r"connection lost.*")]
        return fail("radio_pause", "client exited with %d: %s" % (rc, lost[-1:]))
    keys = key_times(log)
    if "PLAY" not in keys:
        return fail("radio_pause", "keys not sent: %s" % sorted(keys))
    pos = status_positions(log, since=keys["PLAY"][0] + 1.5)
    if len(pos) < 3:
        return fail("radio_pause", "no sound after Play: %s" % pos[:3])
    moved, took = pos[-1][1] - pos[0][1], pos[-1][0] - pos[0][0]
    if abs(moved - took) > 1.5:
        return fail("radio_pause", "after Play the sound moved %.1f s in %.1f s" % (moved, took))
    ok("radio_pause", "still connected after 15 s paused, then sound in real time")

def log_time(log, pattern):
    """[(epoch seconds, match)] of the client log lines matching pattern."""
    day = datetime.now().strftime("%Y-%m-%d ")
    out = []
    for l in open(log, errors="replace"):
        m = re.match(r"(\d\d:\d\d:\d\d\.\d+) (.*)", l)
        if m:
            k = re.search(pattern, m.group(2))
            if k:
                t = datetime.strptime(day + m.group(1), "%Y-%m-%d %H:%M:%S.%f").timestamp()
                out.append((t, k))
    return out


def start_fbfe(work, name):
    """xineliboutput's vdr-fbfe, headless: the same protocol code as
    vdr-sxfe (libxine2-xvdr), answers GETSTC, sends no extensions."""
    log = os.path.join(work, name + "-fbfe.log")
    p = subprocess.Popen(["vdr-fbfe", "--video=none", "--audio=none", "--nokbd",
                          "xvdr+tcp://127.0.0.1:37890"],
                         stdout=open(log, "w"), stderr=subprocess.STDOUT)
    time.sleep(1.5)
    return p, log


# vdr-fbfe log lines that show a protocol mismatch: an ARGB OSD to a client
# that did not ask for it, a window it never got
FBFE_ERRORS = r"invalid parameter|ARGB overlay not supported|non-existing OSD"
# its clock tuning running in a paused replay: it was not made the timing
# master (MASTER 1). Only an error when it is the only client; next to a
# CLOCK client (the master) it tunes its clock, as with xineliboutput when
# it is not the first client.
FBFE_NOT_MASTER = r"assertion failed"


def stop_fbfe(fe, master=False):
    """None if vdr-fbfe was still connected at the end and logged no
    protocol error, else what went wrong. `master`: it is the only client."""
    p, log = fe
    alive = p.poll() is None
    p.terminate()
    try:
        p.wait(5)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
    if not alive:
        return "vdr-fbfe lost its connection"
    pattern = FBFE_ERRORS + ("|" + FBFE_NOT_MASTER if master else "")
    errors = sorted(set(m.group(0) for l in open(log, errors="replace")
                        for m in [re.search(r"\] (.*(%s).*)" % pattern, l)] if m))
    return "vdr-fbfe: %s" % errors[:3] if errors else None


def plugin_stat():
    """mpvfe's STAT: (bytes handed out, bytes dropped, [client lines])."""
    if PLUGIN != "mpvfe":
        return None
    lines = svdrp.command(["PLUG mpvfe STAT"])[0][1]
    m = re.search(r"stream (\d+) bytes, \d+ writes, dropped (\d+) bytes", lines[0])
    return int(m.group(1)), int(m.group(2)), [l for l in lines[1:] if l.startswith("client")]


def live_senders():
    """livetv.sh streams running (iptv kills the old one on a switch)."""
    r = subprocess.run(["pgrep", "-fa", "udp://127.0.0.1"], capture_output=True, text=True)
    return [l.split()[0] + ":" + ("SD" if "/SD/" in l else "HD") for l in r.stdout.splitlines()
            if "ffmpeg" in l]


def check_live(client, work, check, join=False, fbfe=False):
    """Live TV (the iptv plugin, livetv.sh): after each channel switch the
    client shows the new channel's picture (size) within 4 s and then plays
    in real time, and with `join` a client that connects to a running channel
    does the same (the plugin keeps the PAT/PMT for it). `fbfe`: a vdr-fbfe
    is connected the whole time and stays connected."""
    fe = start_fbfe(work, check) if fbfe else None
    segments = []
    senders = []
    if join:
        svdrp.command(["CHAN 3"])
        time.sleep(4)
        segments.append((time.time(), "1280x720"))
        p, log, osd = run_client(client, work, check, "sleep:1000", 12)
    else:
        p, log, osd = run_client(client, work, check, "sleep:1000", 30)
        time.sleep(2)
        for ch, size in ((2, "720x576"), (3, "1280x720"), (2, "720x576")):
            segments.append((time.time(), size))
            svdrp.command(["CHAN %d" % ch])
            time.sleep(8)
            senders.append(live_senders())
    rc = p.wait()
    stat = plugin_stat()
    fe_error = stop_fbfe(fe) if fe else None
    if rc != 0:
        lost = [m.group(0) for t, m in log_time(log, r"connection lost.*")]
        return fail(check, "client exited with %d: %s" % (rc, lost[-1:]))
    shown = [t for t, m in log_time(log, r"first video frame after restart shown")]
    sizes = log_time(log, r"VO: \[null\] (\d+x\d+)")
    ends = [t for t, size in segments[1:]] + [time.time()]
    report = []
    for (t0, size), t1 in zip(segments, ends):
        first = [t for t in shown if t0 <= t < t1]
        if not first:
            return fail(check, "no picture within %.0f s of the switch to %s" % (t1 - t0, size))
        got = [m.group(1) for t, m in sizes if t0 <= t < t1]
        if size not in got:
            return fail(check, "picture size %s after the switch, expected %s" % (got, size))
        if first[0] - t0 > 4.0:
            return fail(check, "first picture %.1f s after the switch to %s" % (first[0] - t0, size))
        # from 2.5 s after the first picture: after a live start the client
        # may hold the picture once while it builds its buffer (VDR 2.6,
        # up to 1 s, docs/lessons.md); after that it must run in real time
        pos = status_positions(log, since=first[0] + 2.5)
        pos = [(t, x) for t, x in pos if t < t1 - 0.5]
        if len(pos) < 3:
            return fail(check, "the picture did not run after the switch to %s" % size)
        moved, took = pos[-1][1] - pos[0][1], pos[-1][0] - pos[0][0]
        if abs(moved - took) > 1.0:
            return fail(check, "%s: the picture moved %.1f s in %.1f s (live stream senders "
                        "after each switch: %s)" % (size, moved, took, senders))
        report.append("%s %.1f s" % (size, first[0] - t0))
    if stat and stat[1]:
        return fail(check, "the plugin dropped %d bytes" % stat[1])
    if fe_error:
        return fail(check, fe_error)
    ok(check, "first picture after %s%s" % (", ".join(report),
                                            ", vdr-fbfe connected too" if fbfe else ""))


def check_fbfe_resume(client, work):
    """vdr-fbfe alone (vdr-sxfe compatibility): replay from 0:00:20,
    pause after 8 s, Stop. VDR saves the resume point from the position
    the frontend reports (GETSTC), 10 s before it (RESUMEBACKUP) at the
    previous I-frame: about 0:00:18."""
    check = "fbfe_resume"
    n = recordings()["HD"]
    fe = start_fbfe(work, check)
    t0 = time.time()
    svdrp.command(["PLAY %d 0:00:20" % n])
    time.sleep(8)
    svdrp.command(["HITK Pause"])
    paused = 20 + time.time() - t0
    time.sleep(3)
    stat = plugin_stat()
    svdrp.command(["HITK Stop"])
    time.sleep(1)
    fe_error = stop_fbfe(fe, master=True)
    if fe_error:
        return fail(check, fe_error)
    res = glob.glob(os.path.join(work, "video", "HD", "*.rec", "resume"))
    m = re.search(r"I[= ](\d+)", open(res[0]).read()) if res else None
    if not m:
        return fail(check, "no resume point saved")
    saved = int(m.group(1)) / 50.0 + 10  # the position VDR got, to about one GOP
    if stat and stat[1]:
        return fail(check, "the plugin dropped %d bytes" % stat[1])
    if not -2.0 < saved - paused < 1.0:
        return fail(check, "paused at about %.1f s, VDR saved %.1f s" % (paused, saved))
    ok(check, "paused at about %.1f s, VDR saved %.1f s (%+.1f)" % (paused, saved, saved - paused))


def check_resume(client, work, rec, check, key, start, fbfe=False):
    """Replay from `start`, press `key` (FORWARD, REWIND or PAUSE) for 1.5 s,
    then Play: replay goes on from the picture shown when Play was pressed
    (within 1.5 s) and in real time. The picture shown in trick play is the
    last one the client reported (CLOCK, mpvfe plugin), else the newest one
    received, about 3 pictures ahead (docs/lessons.md). The first FastFwd
    is the fastest speed (VDR's MultiSpeedMode is off): one frame per
    I-frame, 25 s of recording per second with 1 s GOPs; at the end VDR
    would stop replay, and Play would then start it from the beginning."""
    n = recordings()[rec]
    fe = start_fbfe(work, check) if fbfe else None
    p, log, osd = run_client(client, work, check,
                             "sleep:6000,%s,sleep:1500,PLAY,sleep:7000" % key, 16)
    time.sleep(2)
    svdrp.command(["PLAY %d %s" % (n, start)])
    p.wait()
    stat = plugin_stat()
    svdrp.command(["HITK Stop"])
    fe_error = stop_fbfe(fe) if fe else None
    if fe_error:
        return fail(check, fe_error)
    if stat and stat[1]:
        return fail(check, "the plugin dropped %d bytes" % stat[1])
    keys = log_time(log, r"key (\S+) -> ")
    t_play = [t for t, k in keys if k.group(1) == "PLAY"]
    t_key = [t for t, k in keys if k.group(1) == key]
    if not t_play or not t_key:
        return fail(check, "keys not sent: %s" % [k.group(1) for t, k in keys])
    t_key, t_play = t_key[0], t_play[0]
    if key == "PAUSE":
        before = [pos for t, pos in status_positions(log) if t < t_key]
        shown = before[-1] + (t_key - status_positions(log)[len(before) - 1][0]) if before else None
    else:
        pics = [(t, int(k.group(1))) for t, k in log_time(log, r"-> CLOCK \d+ (\d+) ")
                if t_key < t < t_play]
        if not pics:
            pics = [(t, int(k.group(1)))
                    for t, k in log_time(log, r"trick picture \d+: pts (\d+) ->")
                    if t_key < t < t_play]
        shown = pics[-1][1] / 90000.0 if pics else None
    if shown is None:
        return fail(check, "no picture before Play")
    after = status_positions(log, since=t_play + 1.5)
    if len(after) < 3:
        return fail(check, "no picture after Play")
    moved, took = after[-1][1] - after[0][1], after[-1][0] - after[0][0]
    resumed = after[0][1] - (after[0][0] - t_play)  # position when Play was pressed
    if abs(moved - took) > 1.0:
        return fail(check, "after Play the picture moved %.1f s in %.1f s" % (moved, took))
    if abs(resumed - shown) > 1.5:
        return fail(check, "Play resumed %+.1f s from the picture shown (%.1f s)"
                    % (resumed - shown, shown))
    ok(check, "resumed %+.1f s from the picture shown, then in real time%s"
       % (resumed - shown, ", vdr-fbfe connected too" if fbfe else ""))


def key_times(log):
    """{key name: [epoch seconds]} of the keys the client sent."""
    out = {}
    for t, k in log_time(log, r"key (\S+) -> "):
        out.setdefault(k.group(1), []).append(t)
    return out


def positions_between(log, t0, t1, pts0):
    """Recording time of the picture shown (status lines) between t0 and t1."""
    return [p - pts0 for t, p in status_positions(log, since=t0) if t <= t1]


def check_last_mark(client, work, rec, check):
    """Cutting marks ("Pause at last mark" on): replay from 0:01:10, key 9
    jumps to the last mark (1:40) and shows a still picture there ("Pause
    on mark jump"); Play then pauses at the mark again (VDR 2.8: once the
    frontend reports the mark's frame; 2.6: once the buffer is empty) with
    the picture of the mark on screen, not black (vdr-portal.de thread
    137622: VDR 2.8 took the still picture's position as "mark reached"
    before anything was shown)."""
    n = recordings()[rec]
    p, log, osd = run_client(client, work, check, "sleep:6000,9,sleep:4000,PLAY,sleep:6000", 18)
    time.sleep(2)
    svdrp.command(["PLAY %d 0:01:10" % n])
    p.wait()
    svdrp.command(["HITK Stop"])
    keys = key_times(log)
    if "9" not in keys or "PLAY" not in keys:
        return fail(check, "keys not sent: %s" % sorted(keys))
    pts0, mark = start_pts(work, rec), 100.0
    still = positions_between(log, keys["9"][0] + 1.5, keys["PLAY"][0], pts0)
    if not still or any(abs(s - mark) > 0.7 for s in still):
        return fail(check, "after key 9 the still picture is not the last mark (%.0f s): %s"
                    % (mark, ["%.2f" % s for s in still]))
    after = positions_between(log, keys["PLAY"][0] + 2.0, time.time(), pts0)
    if len(after) < 2:
        return fail(check, "after Play at the last mark no picture is shown")
    if any(abs(s - mark) > 0.7 for s in after):
        return fail(check, "after Play at the last mark the picture is not at the mark: %s"
                    % ["%.2f" % s for s in after])
    ok(check, "still picture at the last mark (%+.2f s), Play paused there with the picture "
       "shown (%+.2f s)" % (still[-1] - mark, after[-1] - mark))


def check_still_skip(client, work, rec, check):
    """Still pictures: replay from 0:00:20, Pause, key 3 (skip forward 7 s,
    AdaptiveSkipInitial) shows a still picture 7 s later (VDR's Goto with
    Still), Play resumes from it in real time."""
    n = recordings()[rec]
    p, log, osd = run_client(client, work, check,
                             "sleep:6000,PAUSE,sleep:2500,3,sleep:3000,PLAY,sleep:6000", 19)
    time.sleep(2)
    svdrp.command(["PLAY %d 0:00:20" % n])
    p.wait()
    svdrp.command(["HITK Stop"])
    keys = key_times(log)
    if not all(k in keys for k in ("PAUSE", "3", "PLAY")):
        return fail(check, "keys not sent: %s" % sorted(keys))
    pts0 = start_pts(work, rec)
    paused = positions_between(log, keys["PAUSE"][0] + 1.0, keys["3"][0], pts0)
    still = positions_between(log, keys["3"][0] + 1.5, keys["PLAY"][0], pts0)
    if not paused or not still:
        return fail(check, "no picture while paused (%s) or after key 3 (%s)" % (paused, still))
    if max(still) - min(still) > 0.1:
        return fail(check, "the still picture moves: %s" % ["%.2f" % s for s in still])
    if abs(still[-1] - paused[-1] - 7.0) > 1.0:
        return fail(check, "key 3 moved the picture %+.1f s, not 7 s" % (still[-1] - paused[-1]))
    after = status_positions(log, since=keys["PLAY"][0] + 1.5)
    if len(after) < 3:
        return fail(check, "no picture after Play")
    moved, took = after[-1][1] - after[0][1], after[-1][0] - after[0][0]
    resumed = after[0][1] - pts0 - (after[0][0] - keys["PLAY"][0])
    if abs(moved - took) > 1.0:
        return fail(check, "after Play the picture moved %.1f s in %.1f s" % (moved, took))
    if abs(resumed - still[-1]) > 1.5:
        return fail(check, "Play resumed %+.1f s from the still picture" % (resumed - still[-1]))
    ok(check, "still picture %+.1f s after the paused one, Play resumed %+.1f s from it"
       % (still[-1] - paused[-1], resumed - still[-1]))


def check_join_paused(client, work, rec, check):
    """A client joins a paused replay (the one that paused it has left) and
    presses Play: the replay goes on in real time on the new client. The
    mpvfe plugin held VDR back for good: PACE counted the data handed to
    the client that left, and the new one could not report a picture."""
    n = recordings()[rec]
    first, log0, _ = run_client(client, work, check + "-first", "sleep:6000,PAUSE,sleep:1500", 8)
    time.sleep(2)
    svdrp.command(["PLAY %d 0:00:20" % n])
    first.wait()
    time.sleep(1)
    p, log, osd = run_client(client, work, check, "sleep:3000,PLAY,sleep:7000", 11)
    p.wait()
    svdrp.command(["HITK Stop"])
    keys0, keys = key_times(log0), key_times(log)
    if "PAUSE" not in keys0 or "PLAY" not in keys:
        return fail(check, "keys not sent: %s, %s" % (sorted(keys0), sorted(keys)))
    pts0 = start_pts(work, rec)
    paused = positions_between(log0, 0, keys0["PAUSE"][0], pts0)
    if not paused:
        return fail(check, "the first client showed no picture before Pause")
    after = status_positions(log, since=keys["PLAY"][0] + 1.5)
    if len(after) < 3:
        return fail(check, "no picture after Play")
    moved, took = after[-1][1] - after[0][1], after[-1][0] - after[0][0]
    if abs(moved - took) > 1.0:
        return fail(check, "after Play the picture moved %.1f s in %.1f s" % (moved, took))
    resumed = after[0][1] - pts0 - (after[0][0] - keys["PLAY"][0])
    # VDR goes on from what it read last: measured +4 s with VDR 2.8.4, +8 s
    # with 2.6.9 (same dvbplayer code; cause not settled)
    if not -1.0 <= resumed - paused[-1] <= 10.0:
        return fail(check, "Play resumed %+.1f s from the paused picture" % (resumed - paused[-1]))
    ok(check, "Play resumed %+.1f s from the paused picture, then in real time"
       % (resumed - paused[-1]))


def check_frozen_client(client, work, rec, check, freeze_clock):
    """Two clients replay a recording and one of them freezes (SIGSTOP, as a
    suspended machine or a hung process): replay goes on for the other one.
    The mpvfe plugin waited for every client's data queue, or for the
    frozen clock client's reports (PACE), and replay stopped for everyone
    until the frozen one went away (vdr-portal.de thread 137622, 2027-01)."""
    if PLUGIN != "mpvfe":
        return fail(check, "not checked with this plugin")
    n = recordings()[rec]
    a, log_a, _ = run_client(client, work, check + "-a", "sleep:1000", 70)
    time.sleep(2)
    b, log_b, _ = run_client(client, work, check + "-b", "sleep:1000", 70)
    time.sleep(2)
    clock, clients = clock_client_id(None)
    svdrp.command(["PLAY %d 0:00:20" % n])
    time.sleep(4)
    frozen, watcher, log = (a, b, log_b) if freeze_clock else (b, a, log_a)
    frozen.send_signal(signal.SIGSTOP)
    t_stop = time.time()
    watcher.wait()
    t_end = time.time()
    frozen.send_signal(signal.SIGCONT)
    try:
        frozen.wait(timeout=10)
    except subprocess.TimeoutExpired:
        frozen.kill()
        frozen.wait()
    svdrp.command(["HITK Stop"])
    if len(clients) != 2 or clock != min(clients):
        return fail(check, "not two clients, the first with the clock: %s %s" % (clock, clients))
    before = status_positions(log, since=t_stop - 3)
    if not before or before[0][0] > t_stop:
        return fail(check, "no replay before the freeze")
    after = status_positions(log, since=t_end - 15)
    if len(after) < 3:
        return fail(check, "replay stopped for good when the other client froze")
    moved, took = after[-1][1] - after[0][1], after[-1][0] - after[0][0]
    if abs(moved - took) > 1.0:
        return fail(check, "at the end the picture moved %.1f s in %.1f s" % (moved, took))
    # longest time the picture stood after the freeze
    stood, since = 0.0, None
    for (t, p), (t1, p1) in zip(before, before[1:]):
        if p1 - p < 0.5 * (t1 - t):
            since = t if since is None else since
            stood = max(stood, t1 - since)
        else:
            since = None
    ok(check, "replay went on; it stood for %.0f s after the freeze" % stood)


class VdrSyslog:
    """VDR's log messages: it writes them to syslog, which the container
    does not have (vdr.log holds only what goes to stderr). Opened lazily
    by the C library, so it can appear while VDR runs. A thread reads:
    VDR stands still when the socket's short queue is full."""

    def __init__(self):
        if os.path.exists("/dev/log"):
            os.unlink("/dev/log")
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind("/dev/log")
        os.chmod("/dev/log", 0o666)
        self.sock.settimeout(0.2)
        self.lines = []
        self.stop = False
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()

    def _read(self):
        while not self.stop:
            try:
                self.lines.append(self.sock.recv(65536).decode(errors="replace"))
            except socket.timeout:
                pass

    def count(self, text):
        """Messages with this text so far."""
        return sum(text in l for l in list(self.lines))

    def close(self):
        os.unlink("/dev/log")
        self.stop = True
        self.thread.join()
        self.sock.close()


def check_frozen_paused(client, work, rec, check):
    """The only client freezes (SIGSTOP) while replay is paused, when it is
    never closed: keys that show another picture do not wait for it every
    time. VDR's thread stood for 1 s per request, 2 s per picture. Once the
    client runs again, it is asked again and Play goes on."""
    if PLUGIN != "mpvfe":
        return fail(check, "not checked with this plugin")
    n = recordings()[rec]
    syslog = VdrSyslog()
    p, log, _ = run_client(client, work, check, "sleep:1000", 40)
    time.sleep(2)
    svdrp.command(["PLAY %d 0:00:20" % n])
    time.sleep(4)
    svdrp.command(["HITK Pause"])
    time.sleep(2)

    def waits():
        return syslog.count("no reply to ")

    before = waits()
    p.send_signal(signal.SIGSTOP)
    for key in "33131":  # the only ones that show a still picture then
        svdrp.command(["HITK " + key])
        time.sleep(2.5)
    frozen = waits() - before
    p.send_signal(signal.SIGCONT)
    time.sleep(2)
    svdrp.command(["HITK 3"])
    time.sleep(1.5)
    again = waits() - before - frozen
    syslog.close()
    svdrp.command(["HITK Play"])
    t_play = time.time()
    p.wait()
    svdrp.command(["HITK Stop"])
    after = status_positions(log, since=t_play + 2)
    if frozen < 1:
        return fail(check, "VDR asked the frozen client nothing")
    if frozen > 1:
        return fail(check, "VDR waited %d times for the frozen client" % frozen)
    if again:
        return fail(check, "no answer from the client after it runs again")
    if len(after) < 3:
        return fail(check, "no picture after Play")
    moved, took = after[-1][1] - after[0][1], after[-1][0] - after[0][0]
    if abs(moved - took) > 1.0:
        return fail(check, "after Play the picture moved %.1f s in %.1f s" % (moved, took))
    ok(check, "VDR waited for the frozen client once, then it played on")


class StuckClient:
    """A client of the mpvfe plugin that takes all its data but never shows
    a picture, so it sends no CLOCK report: a vdr-mpvfe whose audio output
    does not start (real VDR machine after its HDMI cable was pulled).
    It answers the server's requests, as that client did."""

    def __init__(self, host="127.0.0.1", port=37890):
        self.ctrl = socket.create_connection((host, port))
        self.buf = b""
        self.ctrl.sendall(b"CONTROL\r\n")
        greeting = self._line()
        cid = int(self._line().split()[1])
        if greeting.rstrip().endswith("EXT"):
            self.ctrl.sendall(b"EXT CLOCK PACE\r\n")
        ip, lport = self.ctrl.getsockname()
        self.data = socket.create_connection((host, port))
        self.data.sendall(("DATA %d 0x%08x:%d %s\r\n" % (
            cid, struct.unpack("!I", socket.inet_aton(ip))[0], lport, ip)).encode())
        self.ctrl.sendall(b"CONFIG\r\n")
        self.bytes = 0
        self.stop = False
        for f in (self._control, self._read_data):
            threading.Thread(target=f, daemon=True).start()

    def _fill(self, n):
        while len(self.buf) < n:
            d = self.ctrl.recv(65536)
            if not d:
                raise EOFError
            self.buf += d

    def _line(self):
        while b"\r\n" not in self.buf:
            self._fill(len(self.buf) + 1)
        l, self.buf = self.buf.split(b"\r\n", 1)
        return l.decode("latin-1")

    def _skip(self, n):
        self._fill(n)
        self.buf = self.buf[n:]

    def _control(self):
        token = 0
        try:
            while not self.stop:
                l = self._line()
                if l == "OSDCMD":  # header, palette, data (docs/protocol.md)
                    self._fill(1)
                    self._fill(self.buf[0])
                    h = self.buf[:self.buf[0]]
                    datalen, = struct.unpack(">I", h[24:28])
                    colors, = struct.unpack(">I", h[40:44])
                    n = len(h) + (colors * 4 if any(h[44:52]) else 0) + \
                        (datalen if any(h[32:40]) else 0)
                    self._skip(n)
                elif l.startswith("TOKEN "):
                    token = int(l.split()[1])
                elif l == "SYNC":
                    self.ctrl.sendall(b"RESULT %d 1\r\n" % token)
                elif l.startswith("FLUSH ") or l.split(" ")[0] in ("GETPOS", "GETLENGTH",
                                                                  "PLAYFILE"):
                    self.ctrl.sendall(b"RESULT %d %d\r\n" % (token, 0 if l[0] == "F" else -1))
        except (OSError, EOFError):
            pass

    def _read_data(self):
        try:
            while not self.stop:
                d = self.data.recv(1 << 20)
                if not d:
                    break
                self.bytes += len(d)
        except OSError:
            pass

    def close(self):
        self.stop = True
        for s in (self.ctrl, self.data):
            try:
                s.close()
            except OSError:
                pass


def check_stuck_clock(client, work, rec, check):
    """The clock client takes its data but never shows a picture, so it
    reports none: replay goes on for the other client after a few seconds.
    PACE followed that client and held VDR, and with it every client, for
    good (real VDR machine, its client's audio output did not start after
    the HDMI cable was pulled, 2027-01-01)."""
    if PLUGIN != "mpvfe":
        return fail(check, "not checked with this plugin")
    n = recordings()[rec]
    stuck = StuckClient()
    time.sleep(1)
    p, log, _ = run_client(client, work, check, "sleep:1000", 40)
    time.sleep(2)
    clock, clients = clock_client_id(None)
    svdrp.command(["PLAY %d 0:00:20" % n])
    t_play = time.time()
    p.wait()
    t_end = time.time()
    (code, stat), = svdrp.command(["PLUG mpvfe STAT"])
    svdrp.command(["HITK Stop"])
    stuck.close()
    if len(clients) != 2 or clock != min(clients):
        return fail(check, "not two clients, the stuck one with the clock: %s %s"
                    % (clock, clients))
    if stuck.bytes < 1000000:
        return fail(check, "the stuck client got only %d bytes" % stuck.bytes)
    after = status_positions(log, since=t_end - 15)
    if len(after) < 3:
        return fail(check, "replay stopped for good (the stuck client got %.1f MB)"
                    % (stuck.bytes / 1e6))
    moved, took = after[-1][1] - after[0][1], after[-1][0] - after[0][0]
    if abs(moved - took) > 1.0:
        return fail(check, "at the end the picture moved %.1f s in %.1f s" % (moved, took))
    if not any(", stuck" in l for l in stat):
        return fail(check, "STAT does not mark the stuck client: %s" % stat)
    pos = status_positions(log, since=t_play)
    stood, since = 0.0, None
    for (t, q), (t1, q1) in zip(pos, pos[1:]):
        if q1 - q < 0.5 * (t1 - t):
            since = t if since is None else since
            stood = max(stood, t1 - since)
        else:
            since = None
    ok(check, "replay went on; the picture stood for %.0f s at most" % stood)


def vdr_pid(work):
    return int(open(os.path.join(work, "vdr", "vdr.pid")).read())


def cpu_seconds(pid):
    """CPU time of a process so far, all threads."""
    f = open("/proc/%d/stat" % pid).read().rsplit(")", 1)[1].split()
    return (int(f[11]) + int(f[12])) / os.sysconf("SC_CLK_TCK")


def cpu_share(pid, secs=2.0):
    t, c = time.time(), cpu_seconds(pid)
    time.sleep(secs)
    return (cpu_seconds(pid) - c) / (time.time() - t)


def open_control(host="127.0.0.1", port=37890):
    """A control connection of the bench's own: (socket, client id)."""
    s = socket.create_connection((host, port), 5)
    s.sendall(b"CONTROL\r\n")
    buf = b""
    while buf.count(b"\r\n") < 2:
        d = s.recv(4096)
        if not d:
            raise EOFError("control connection refused: %r" % buf)
        buf += d
    return s, int(buf.split(b"\r\n")[1].split()[1])


def check_data_reset(client, work):
    """A data connection that is reset right after its DATA line (a client
    killed at that moment). The mpvfe plugin closed it but kept its number
    for the client: its thread took a whole core, and the next file VDR
    opened got that number and was closed in turn."""
    check = "data_reset"
    if PLUGIN != "mpvfe":
        return fail(check, "not checked with this plugin")
    pid = vdr_pid(work)
    before = cpu_share(pid)
    ctrl, cid = open_control()
    ctrl.sendall(b"CONFIG\r\n")
    time.sleep(0.5)
    # Once: the next connection would get the same number, and the plugin
    # then closed that one and the client with it.
    d = socket.create_connection(("127.0.0.1", 37890), 5)
    time.sleep(0.3)  # accepted: a reset before that is refused
    d.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    d.sendall(b"DATA %d 0x7f000001:1 127.0.0.1\r\n" % cid)
    d.close()  # RST
    time.sleep(0.3)
    share = cpu_share(pid)
    (code, stat), = svdrp.command(["PLUG mpvfe STAT"])
    ctrl.close()
    if share > before + 0.3:
        return fail(check, "VDR uses %.0f %% of a core after the reset, %.0f %% before"
                    % (100 * share, 100 * before))
    if any(re.match(r"client %d \S+ ready" % cid, l) for l in stat):
        return fail(check, "the client counts as connected: %s" % stat)
    ok(check, "the reset connection is gone, VDR uses %.0f %% of a core" % (100 * share))


def check_idle_connections(client, work):
    """Connections that say nothing, and a client without a data connection,
    are closed. The mpvfe plugin kept all of them for good: at VDR's limit
    of open files no recording could start, and the plugin's thread took a
    whole core because it could not accept the next one."""
    check = "idle_connections"
    if PLUGIN != "mpvfe":
        return fail(check, "not checked with this plugin")
    pid = vdr_pid(work)
    fds = lambda: len(os.listdir("/proc/%d/fd" % pid))
    svdrp.command(["PLUG mpvfe STAT"])
    before = fds()
    ctrl, cid = open_control()
    idle = []
    for _ in range(60):
        idle.append(socket.create_connection(("127.0.0.1", 37890), 5))
        time.sleep(0.01)
    time.sleep(0.5)
    most = fds() - before
    # a real client gets in meanwhile
    p, log, _ = run_client(client, work, check, "sleep:1000", 5)
    p.wait()
    text = open(log, errors="replace").read()
    served = "<- CONFIG END" in text and "connection lost" not in text
    time.sleep(7)
    later = fds() - before
    # No descriptors left for the next connection: VDR's limit, as root in
    # the container lowered to what is open now.
    lim = subprocess.run(["setpriv", "--reuid=vdr", "--regid=vdr", "--clear-groups", "prlimit",
                          "--pid", str(pid), "--nofile=%d:" % (fds_max(pid) + 1)],
                         capture_output=True, text=True)
    extra = [socket.create_connection(("127.0.0.1", 37890), 5) for _ in range(3)]
    share = cpu_share(pid)
    time.sleep(20)
    ctrl.settimeout(2)
    try:  # CONTROL without DATA: closed after 30 s
        closed = not ctrl.recv(4096)
    except socket.timeout:
        closed = False
    for s in idle + extra + [ctrl]:
        s.close()
    if lim.returncode:
        return fail(check, "cannot set VDR's file limit: %s" % lim.stderr.strip())
    if not served:
        return fail(check, "a client could not connect next to the idle connections")
    if most > 20 or later > 2:
        return fail(check, "60 idle connections: %d kept at once, %d after 12 s" % (most, later))
    if share > 0.3:
        return fail(check, "without free descriptors VDR uses %.0f %% of a core" % (100 * share))
    if not closed:
        return fail(check, "a client without a data connection is kept")
    ok(check, "60 idle connections: %d kept at once, %d after 12 s; without free descriptors "
       "VDR uses %.0f %% of a core" % (most, later, 100 * share))


def fds_max(pid):
    """Highest descriptor number a process has open."""
    return max(int(f) for f in os.listdir("/proc/%d/fd" % pid))


def check_remote_names(client, work):
    """Keys under ever new remote names ("KEY <remote> <key>"): the mpvfe
    plugin made a cRemote of each, which VDR keeps until it ends."""
    check = "remote_names"
    if PLUGIN != "mpvfe":
        return fail(check, "not checked with this plugin")
    pid = vdr_pid(work)
    ctrl, cid = open_control()

    def send(first, n):
        for i in range(first, first + n):
            ctrl.sendall(b"KEY %06d%s none\r\n" % (i, b"x" * 3000))
        # answered once all lines before it are handled
        ctrl.sendall(b"PIPE OPEN\r\n")
        buf = b""
        while b"PIPE: " not in buf:
            buf += ctrl.recv(4096)

    ctrl.settimeout(60)
    send(0, 100)
    before = rss_kb(pid)
    send(100, 10000)  # 30 MB of names
    grown = rss_kb(pid) - before
    ctrl.close()
    if grown > 5000:
        return fail(check, "10000 remote names: VDR grew by %d kB" % grown)
    ok(check, "10000 remote names: VDR grew by %d kB" % grown)


def check_fastfwd_fields(client, work, rec, check):
    """Fast forward through pictures in two PES each (interlaced HD coded
    as fields): a steady flow of whole pictures, none the decoder rejects,
    and Play resumes from the picture shown. The mpvfe plugin's PACE
    stopped VDR between the two PES of a picture; the client ended the
    stream after 0.5 s without data, then got the second half alone (real
    BBC HD recording: 6 pictures a second, "non-existing PPS")."""
    n = recordings()[rec]
    p, log, osd = run_client(client, work, check, "sleep:6000,FORWARD,sleep:3000,PLAY,sleep:6000",
                             16)
    time.sleep(2)
    svdrp.command(["PLAY %d 0:00:10" % n])
    p.wait()
    svdrp.command(["HITK Stop"])
    keys = key_times(log)
    if "FORWARD" not in keys or "PLAY" not in keys:
        return fail(check, "keys not sent: %s" % sorted(keys))
    t_key, t_play = keys["FORWARD"][0], keys["PLAY"][0]
    pics = [t for t, m in log_time(log, r"trick picture \d+: pts") if t_key < t < t_play]
    errors = [t for t, m in log_time(log, r"Error while decoding frame|non-existing PPS")
              if t_key < t < t_play + 1.0]
    rate = len(pics) / (t_play - t_key)
    if errors:
        return fail(check, "%d decoding errors in fast forward (%d pictures)"
                    % (len(errors), len(pics)))
    if rate < 10:
        return fail(check, "%.1f pictures a second in fast forward" % rate)
    after = status_positions(log, since=t_play + 1.5)
    if len(after) < 3:
        return fail(check, "no picture after Play")
    moved, took = after[-1][1] - after[0][1], after[-1][0] - after[0][0]
    if abs(moved - took) > 1.0:
        return fail(check, "after Play the picture moved %.1f s in %.1f s" % (moved, took))
    ok(check, "%.0f pictures a second in fast forward, none rejected, then real time" % rate)


def check_jump(client, work, rec, check):
    """A jump in replay: from 0:00:20, Yellow (SkipSeconds 30) moves the
    picture 30 s on, then it plays in real time."""
    n = recordings()[rec]
    p, log, osd = run_client(client, work, check, "sleep:6000,F3,sleep:7000", 14)
    time.sleep(2)
    svdrp.command(["PLAY %d 0:00:20" % n])
    p.wait()
    svdrp.command(["HITK Stop"])
    keys = key_times(log)
    if "F3" not in keys:
        return fail(check, "key not sent: %s" % sorted(keys))
    t_key = keys["F3"][0]
    before = status_positions(log, since=t_key - 3.0)
    before = [(t, p) for t, p in before if t < t_key]
    after = status_positions(log, since=t_key + 2.0)
    if not before or len(after) < 3:
        return fail(check, "no picture before (%s) or after (%s) the jump" % (before, after))
    at_key = before[-1][1] + (t_key - before[-1][0])
    jumped = after[0][1] - (after[0][0] - t_key) - at_key
    moved, took = after[-1][1] - after[0][1], after[-1][0] - after[0][0]
    if abs(jumped - 30.0) > 1.5:
        return fail(check, "the jump moved the picture %+.1f s, not 30 s" % jumped)
    if abs(moved - took) > 1.0:
        return fail(check, "after the jump the picture moved %.1f s in %.1f s" % (moved, took))
    ok(check, "jumped %+.1f s, then in real time" % jumped)


def check_skip_edited(client, work, rec, check):
    """"Skip edited parts" on: a replay from 0:00:28 goes from the cut at
    0:00:40 straight on at 0:01:00. VDR does not flush there, the PTS jump
    within the stream. The mpvfe plugin took the jump for 20 s of data
    handed out ahead and held VDR (PACE): the picture stood for 2.3 s."""
    n = recordings()[rec]
    p, log, osd = run_client(client, work, check, "sleep:1000", 26)
    time.sleep(2)
    svdrp.command(["PLAY %d 0:00:28" % n])
    p.wait()
    svdrp.command(["HITK Stop"])
    pts0 = start_pts(work, rec)
    pos = [(t, q - pts0) for t, q in status_positions(log)]
    before = [(t, q) for t, q in pos if 30 <= q <= 38.5]
    after = [(t, q) for t, q in pos if 63 <= q <= 75]
    if not before or not after:
        return fail(check, "no picture before or after the cut: %s" % ["%.1f" % q for _, q in pos])
    between = [q for _, q in pos if 41 < q < 59]
    if between:
        return fail(check, "pictures of the part cut out: %s" % ["%.1f" % q for q in between])
    (t0, q0), (t1, q1) = before[0], after[-1]
    lost = (t1 - t0) - (q1 - q0 - 20.0)
    if abs(lost) > 1.0:
        return fail(check, "the cut took %.1f s: %s" % (lost, " ".join(
            "%.1f:%.1f" % (t - t0, q) for t, q in pos if t >= t0)))
    ok(check, "over the cut in real time (%+.1f s)" % lost)


def own_address():
    """The container's address on its network (not loopback)."""
    import socket
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 9))  # no packet is sent
        return s.getsockname()[0]
    finally:
        s.close()


def clock_client_id(stat):
    """(clock client id, {client id: address}) from mpvfe's STAT."""
    (code, lines), = svdrp.command(["PLUG mpvfe STAT"])
    clock = None
    clients = {}
    for l in lines:
        m = re.search(r"clock client (-?\d+)", l)
        if m:
            clock = int(m.group(1))
        m = re.match(r"client (\d+) (\S+) ready", l)
        if m:
            clients[int(m.group(1))] = m.group(2)
    return clock, clients


def check_clock_client(client, work):
    """--clock-client: with two vdr-mpvfe clients, the one from the listed
    address provides the position even when it connects second; when it
    leaves, the other one does."""
    check = "clock_client"
    if PLUGIN != "mpvfe":
        return fail(check, "no --clock-client in this plugin")
    ip = os.environ["VDRFE_TEST_ADDR"]
    a = subprocess.Popen([client, "127.0.0.1", "--vo=null", "--ao=null", "--no-reconnect",
                          "--exit-after", "14"], stdout=subprocess.DEVNULL,
                         stderr=subprocess.STDOUT)
    time.sleep(3)
    first = clock_client_id(None)
    b = subprocess.Popen([client, ip, "--vo=null", "--ao=null", "--no-reconnect",
                          "--exit-after", "5"], stdout=subprocess.DEVNULL,
                         stderr=subprocess.STDOUT)
    time.sleep(3)
    both = clock_client_id(None)
    b.wait()
    time.sleep(1)
    after = clock_client_id(None)
    a.wait()
    by_addr = {v: k for k, v in both[1].items()}
    if first[0] is None or first[1].get(first[0]) != "127.0.0.1":
        return fail(check, "with one client the clock is not from it: %s" % (first,))
    if ip not in by_addr or both[0] != by_addr[ip]:
        return fail(check, "the client from %s does not provide the clock: %s" % (ip, both))
    if after[0] != first[0]:
        return fail(check, "after it left the clock did not go back: %s" % (after,))
    ok(check, "the clock moved to the client from %s and back" % ip)


def rss_kb(pid):
    """Resident memory of a process in kB, or None."""
    try:
        for l in open("/proc/%d/status" % pid):
            if l.startswith("VmRSS:"):
                return int(l.split()[1])
    except OSError:
        return None


def largest_mappings(pid, n=8):
    """The n largest resident mappings of a process, from smaps."""
    maps, cur = [], None
    try:
        for l in open("/proc/%d/smaps" % pid):
            f = l.split()
            if re.match(r"^[0-9a-f]+-[0-9a-f]+ ", l):
                cur = [0, " ".join(f[5:]) or "[anon]", f[0]]
                maps.append(cur)
            elif f[0] == "Rss:" and cur:
                cur[0] = int(f[1])
    except OSError:
        return ""
    maps.sort(reverse=True)
    return "\n".join("  %8d %s %s" % tuple(m) for m in maps[:n]) + \
        "\n  %d mappings, %d kB resident" % (len(maps), sum(m[0] for m in maps))


SOAK_STEPS = [  # SVDRP commands, run in a loop
    ["CHAN 2"], ["CHAN 3"], ["HITK Menu"], ["HITK Down"], ["HITK Back"], ["CHAN 2"],
    ["PLAY {HD} 0:00:30"], ["HITK Pause"], ["HITK Play"], ["HITK FastFwd"], ["HITK Play"],
    ["HITK FastRew"], ["HITK Play"], ["HITK Yellow"], ["HITK Green"], ["HITK Stop"],
    ["PLAY {SD} 0:01:10"], ["HITK 9"], ["HITK Play"], ["HITK Stop"],
    ["PLAY {PES} 0:00:20"], ["HITK FastFwd"], ["HITK Play"], ["HITK Stop"], ["CHAN 3"],
]


def check_soak(client, work):
    """Soak: VDRFE_SOAK_MIN minutes (default 10) of channel switches, menus,
    replay, trick play, jumps and marks, one step every 4 s, with two
    vdr-mpvfe clients. Both stay connected, the plugin drops nothing, VDR's
    and the clients' memory grow by at most 40 MB after the first round
    (glibc's arenas, docs/lessons.md: 14-27 MB in 8-30 min, 61-112 MB
    before), and neither VDR nor the clients log errors of their own. Not
    part of the default run; the machine must not suspend meanwhile."""
    check = "soak"
    minutes = float(os.environ.get("VDRFE_SOAK_MIN", "10"))
    secs = int(minutes * 60)
    recs = recordings()
    vdr_pid = int(open(os.path.join(work, "vdr", "vdr.pid")).read())
    logs = [os.path.join(work, "soak-%d.log" % i) for i in (1, 2)]
    clients = [subprocess.Popen([client, "127.0.0.1", "-v", "--vo=null", "--ao=null",
                                 "--no-reconnect", "--exit-after", str(secs + 30)],
                                stdout=open(l, "w"), stderr=subprocess.STDOUT) for l in logs]
    time.sleep(3)
    t_end = time.time() + secs
    mem = {}
    rounds = 0
    steps = open(os.path.join(work, "soak-steps.log"), "w")  # to match the client logs
    while time.time() < t_end:
        for step in SOAK_STEPS:
            if time.time() >= t_end:
                break
            cmds = [c.format(**recs) for c in step]
            steps.write("%s %s\n" % (time.strftime("%H:%M:%S"), " ".join(cmds)))
            steps.flush()
            svdrp.command(cmds)
            time.sleep(4)
        rounds += 1
        sample = [rss_kb(vdr_pid)] + [rss_kb(c.pid) for c in clients]
        mem.setdefault("first", sample)
        mem["last"] = sample
        print("soak round %d: memory (kB) VDR %s, clients %s / %s" % (rounds, *sample),
              flush=True)
    svdrp.command(["HITK Stop"])
    for c in clients:
        print("soak: largest mappings of client pid %d (kB):" % c.pid)
        print(largest_mappings(c.pid))
    stat = plugin_stat()
    alive = [c.poll() is None for c in clients]
    for c in clients:
        c.wait()
    if not all(alive):
        return fail(check, "a client ended early (exit codes %s)" % [c.returncode for c in clients])
    if any(c.returncode for c in clients):
        return fail(check, "client exit codes %s" % [c.returncode for c in clients])
    if stat and stat[1]:
        return fail(check, "the plugin dropped %d bytes" % stat[1])
    names = ["VDR", "client 1", "client 2"]
    if rounds >= 2:
        for n, a, b in zip(names, mem["first"], mem["last"]):
            if a and b and b - a > 40000:
                return fail(check, "%s memory grew from %d to %d kB in %d rounds"
                            % (n, a, b, rounds - 1))
    # mpv's own errors are about the stream's content: the iptv plugin
    # sometimes delivers up to 2 s of the old channel after a switch, under
    # the new channel's PMT (bench only, docs/lessons.md); counted, not failed
    errors, mpv_errors = [], 0
    for l in logs:
        for x in open(l, errors="replace"):
            if re.search(r"\[error\] mpv\[", x):
                mpv_errors += 1
            elif re.search(r"\[error\]|assert|AddressSanitizer", x):
                errors.append(x.strip())
    vlog = os.path.join(work, "vdr", "vdr.log")
    if os.path.exists(vlog):
        errors += [x.strip() for x in open(vlog, errors="replace")
                   if "ERROR" in x and "mpvfe" in x]
    if errors:
        return fail(check, "%d error lines, first: %s" % (len(errors), errors[0][:200]))
    ok(check, "%d rounds in %.0f min, memory (kB) VDR %s, clients %s / %s, %d mpv errors" % (
        rounds, minutes, *("%d->%d" % (a, b) for a, b in zip(mem["first"], mem["last"])),
        mpv_errors))


def last_osd(osd):
    """The last OSD a client composed (--osd-dump), as RGB, or None."""
    files = sorted(glob.glob(os.path.join(osd, "*.ppm")), key=os.path.getmtime)
    return Image.open(files[-1]).convert("RGB") if files else None


def osd_difference(a, b):
    """Fraction of the pixels that differ between two OSD pictures."""
    if a.size != b.size:
        return 1.0
    pa, pb = a.tobytes(), b.tobytes()
    n = a.size[0] * a.size[1]
    return sum(pa[i:i + 3] != pb[i:i + 3] for i in range(0, 3 * n, 3)) / n


def check_osd_reconnect(client, work):
    """A client that connects while VDR's main menu is open shows all of
    it, not only what VDR redraws next: the first client sees the menu
    open and leaves, then a second one connects (a client reconnecting
    after a lost connection, or started anew) and must show the same
    picture. xineliboutput re-sends only the dirty pixmaps of a true color
    OSD (cXinelibOsd::Refresh), usually nothing; the mpvfe plugin keeps
    the picture."""
    check = "osd_reconnect"
    p, log, osd = run_client(client, work, check, "sleep:1000", 6)
    time.sleep(2)
    svdrp.command(["HITK Menu"])
    p.wait()
    first = last_osd(osd)
    time.sleep(1)
    p2, log2, osd2 = run_client(client, work, check + "-2", "sleep:1000", 5)
    p2.wait()
    second = last_osd(osd2)
    svdrp.command(["HITK Back"])
    if first is None:
        return fail(check, "the first client showed no menu")
    lit = sum(c != (0, 0, 0) for c in first.getdata()) / (first.size[0] * first.size[1])
    if lit < 0.05:
        return fail(check, "the first client showed no menu (%.0f %% of the OSD lit)"
                    % (100 * lit))
    if second is None:
        return fail(check, "the client connecting later showed no OSD")
    diff = osd_difference(first, second)
    if diff > 0.01:
        return fail(check, "the client connecting later shows %.0f %% of the OSD "
                    "differently (the menu covers %.0f %%)" % (100 * diff, 100 * lit))
    ok(check, "the client connecting later shows the whole menu (%.1f %% differ)"
       % (100 * diff))


class OsdRecorder:
    """A client of the bench's own without ARGB, which gets VDR's OSD as
    palette pictures. Records them in order: (re-sent?, window, the command
    without its flags). Every CONFIG line makes the plugin re-send all open
    OSDs, as for a client that connects."""

    SET = (2, 10, 11)  # Set_RLE, Set_HDMV, Set_LUT8

    def __init__(self):
        self.ctrl, cid = open_control()
        self.ctrl.sendall(b"CONFIG\r\n")
        self.data = socket.create_connection(("127.0.0.1", 37890), 5)
        self.data.sendall(b"DATA %d 0x7f000001:1 127.0.0.1\r\n" % cid)
        self.pictures = []
        self.other = set()  # commands with a picture in another format
        self.error = None
        for f in (self._read_osd, self._drain):
            threading.Thread(target=f, daemon=True).start()

    def _drain(self):
        try:
            while self.data.recv(65536):
                pass
        except OSError:
            pass

    def _read_osd(self):
        f = self.ctrl.makefile("rb")
        try:
            for line in iter(f.readline, b""):
                if line != b"OSDCMD\r\n":
                    continue
                h = f.read(62)
                datalen, = struct.unpack(">I", h[24:28])
                colors, = struct.unpack(">I", h[40:44])
                body = f.read(4 * colors if any(h[44:52]) else 0)
                body += f.read(datalen if any(h[32:40]) else 0)
                if h[1] in self.SET:
                    self.pictures.append((bool(h[60] & 2), h[2], h[:60] + h[61:] + body))
                elif h[1] in (12, 13):
                    self.other.add(h[1])
        except (OSError, struct.error, IndexError) as e:
            self.error = e

    def refresh(self):
        self.ctrl.sendall(b"CONFIG\r\n")

    def close(self):
        for s in (self.ctrl, self.data):
            s.shutdown(socket.SHUT_RDWR)
            s.close()


def check_osd_palette_join(client, work):
    """The palette version of osd_reconnect, with clients connecting all the
    time while VDR moves the cursor in its menu: what they are sent is a
    picture VDR has shown, whole, and at the end the one on the screen. The
    mpvfe plugin read VDR's bitmaps in its own thread while VDR drew."""
    check = "osd_palette_join"
    if PLUGIN != "mpvfe":
        return fail(check, "not checked with this plugin")
    rec = OsdRecorder()
    time.sleep(1)
    svdrp.command(["HITK Menu"])
    time.sleep(2)
    stop = threading.Event()

    def join():
        while not stop.is_set():
            rec.refresh()
            time.sleep(0.002)

    joiner = threading.Thread(target=join)
    joiner.start()
    for i in range(60):
        svdrp.command(["HITK " + ("Down" if i % 6 < 3 else "Up")])
        time.sleep(0.1)
    stop.set()
    joiner.join()
    time.sleep(1)  # all of it has arrived
    rec.refresh()
    time.sleep(1)
    pictures = list(rec.pictures)
    svdrp.command(["HITK Back"])
    rec.close()
    if rec.error or rec.other or not pictures:
        return fail(check, "no palette OSD: %d pictures, other commands %s, %s"
                    % (len(pictures), sorted(rec.other), rec.error))
    shown, last, drawn, sent_again, never = set(), {}, 0, 0, 0
    for again, wnd, picture in pictures:
        if again:
            sent_again += 1
            never += picture not in shown
        else:
            drawn += 1
            shown.add(picture)
            last[wnd] = picture
    if sent_again < 100 or drawn < 20:
        return fail(check, "only %d pictures shown, %d sent again" % (drawn, sent_again))
    if never:
        return fail(check, "%d of %d pictures for clients that connect were never shown "
                    "(half drawn)" % (never, sent_again))
    again, wnd, picture = pictures[-1]
    if not again or picture != last.get(wnd):
        return fail(check, "a client that connects last does not get the picture shown")
    ok(check, "%d pictures for clients that connect, each one among the %d VDR showed"
       % (sent_again, drawn))


CHECKS = {
    "progress_sd": lambda c, w: check_replay_progress(c, w, "SD", "progress_sd", 120.0),
    "progress_hd": lambda c, w: check_replay_progress(c, w, "HD", "progress_hd", 120.0),
    "radio": check_radio,
    "radio_pause": check_radio_pause,
    "pause_sd": lambda c, w: check_resume(c, w, "SD", "pause_sd", "PAUSE", "0:00:20"),
    "fastfwd_sd": lambda c, w: check_resume(c, w, "SD", "fastfwd_sd", "FORWARD", "0:00:20"),
    "fastfwd_hd": lambda c, w: check_resume(c, w, "HD", "fastfwd_hd", "FORWARD", "0:00:20"),
    "fastrew_hd": lambda c, w: check_resume(c, w, "HD", "fastrew_hd", "REWIND", "0:01:40"),
    "live_switch": lambda c, w: check_live(c, w, "live_switch"),
    "live_join": lambda c, w: check_live(c, w, "live_join", join=True),
    "fbfe_resume": check_fbfe_resume,
    "mixed_live": lambda c, w: check_live(c, w, "mixed_live", fbfe=True),
    "mixed_pause_sd": lambda c, w: check_resume(c, w, "SD", "mixed_pause_sd", "PAUSE",
                                                "0:00:20", fbfe=True),
    "mixed_fastfwd_hd": lambda c, w: check_resume(c, w, "HD", "mixed_fastfwd_hd", "FORWARD",
                                                  "0:00:20", fbfe=True),
    "osd_reconnect": check_osd_reconnect,
    "osd_palette_join": check_osd_palette_join,
    "last_mark_hd": lambda c, w: check_last_mark(c, w, "HD", "last_mark_hd"),
    "last_mark_sd": lambda c, w: check_last_mark(c, w, "SD", "last_mark_sd"),
    "still_skip_sd": lambda c, w: check_still_skip(c, w, "SD", "still_skip_sd"),
    "still_skip_hd": lambda c, w: check_still_skip(c, w, "HD", "still_skip_hd"),
    "jump_hd": lambda c, w: check_jump(c, w, "HD", "jump_hd"),
    "skip_edited_sd": lambda c, w: check_skip_edited(c, w, "SD", "skip_edited_sd"),
    "skip_edited_hd": lambda c, w: check_skip_edited(c, w, "HD", "skip_edited_hd"),
    "join_paused_hd": lambda c, w: check_join_paused(c, w, "HD", "join_paused_hd"),
    "fastfwd_fields": lambda c, w: check_fastfwd_fields(c, w, "FIELDS", "fastfwd_fields"),
    "pes_progress": lambda c, w: check_replay_progress(c, w, "PES", "pes_progress", 120.0),
    "pes_pause": lambda c, w: check_resume(c, w, "PES", "pes_pause", "PAUSE", "0:00:20"),
    "pes_fastfwd": lambda c, w: check_resume(c, w, "PES", "pes_fastfwd", "FORWARD", "0:00:20"),
    "clock_client": check_clock_client,
    "frozen_clock_hd": lambda c, w: check_frozen_client(c, w, "HD", "frozen_clock_hd", True),
    "frozen_other_hd": lambda c, w: check_frozen_client(c, w, "HD", "frozen_other_hd", False),
    "frozen_paused_hd": lambda c, w: check_frozen_paused(c, w, "HD", "frozen_paused_hd"),
    "data_reset": check_data_reset,
    "idle_connections": check_idle_connections,
    "remote_names": check_remote_names,
    "stuck_clock_hd": lambda c, w: check_stuck_clock(c, w, "HD", "stuck_clock_hd"),
    "soak": check_soak,
}
# run only when named
NOT_BY_DEFAULT = {"soak"}

# mpvfe plugin options per check (start_vdr.sh VDRFE_PLUGIN_ARGS)
CHECK_PLUGIN_ARGS = {
    "clock_client": lambda: "--clock-client=" + os.environ["VDRFE_TEST_ADDR"],
}

# setup.conf lines per check (start_vdr.sh SETUP)
CHECK_SETUP = {
    "last_mark_hd": "PauseAtLastMark = 1",
    "last_mark_sd": "PauseAtLastMark = 1",
    "still_skip_sd": "AdaptiveSkipInitial = 7",
    "still_skip_hd": "AdaptiveSkipInitial = 7",
    "jump_hd": "SkipSeconds = 30",
    "skip_edited_sd": "SkipEdited = 1",
    "skip_edited_hd": "SkipEdited = 1",
}


def start_vdr(work, video):
    """A fresh VDR for every check: a replay stopped by one check can leave
    the recordings menu open, and the next check's Ok would then play the
    selected recording. Resume points are removed too."""
    for f in glob.glob(os.path.join(video, "*", "*.rec", "resume")):
        os.remove(f)
    subprocess.check_call([os.path.join(HERE, "vdr", "start_vdr.sh"),
                           os.path.join(work, "vdr"), video], stdout=subprocess.DEVNULL)


def stop_vdr(work):
    pid = int(open(os.path.join(work, "vdr", "vdr.pid")).read())
    subprocess.call(["kill", str(pid)])
    for _ in range(100):
        try:  # the container's init may not reap it: a zombie has ended too
            if open("/proc/%d/stat" % pid).read().rsplit(")", 1)[1].split()[0] == "Z":
                return
        except OSError:
            return
        time.sleep(0.1)
    subprocess.call(["kill", "-9", str(pid)])


def main():
    client, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    names = sys.argv[3:] or [n for n in CHECKS if n not in NOT_BY_DEFAULT]
    video = os.path.join(work, "video")
    os.makedirs(work, exist_ok=True)
    if not all(glob.glob(os.path.join(video, n, "*.rec", "index")) for n in ("FIELDS", "Radio")):
        subprocess.check_call([os.path.join(HERE, "vdr", "make_recordings.sh"), video, "120"])
    global VDR_VERSION
    version = subprocess.run(["vdr", "--version"], capture_output=True,
                             text=True).stdout.splitlines()[0]
    VDR_VERSION = re.search(r"\((\d+\.\d+)", version).group(1)
    print(version, "with", PLUGIN)
    os.environ["VDRFE_TEST_ADDR"] = own_address()
    plugin_args = os.environ.get("VDRFE_PLUGIN_ARGS", "")
    for name in names:
        os.environ["SETUP"] = CHECK_SETUP.get(name, "")
        extra = CHECK_PLUGIN_ARGS.get(name)
        os.environ["VDRFE_PLUGIN_ARGS"] = (plugin_args + " " + extra()).strip() if extra \
            else plugin_args
        start_vdr(work, video)
        try:
            CHECKS[name](client, work)
        finally:
            stop_vdr(work)
    print("%d failed, %d known failures" % (len(failures), len(known_failures)))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
