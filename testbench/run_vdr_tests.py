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
import subprocess
import sys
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
    ts = glob.glob(os.path.join(work, "video", rec, "*.rec", "00001.ts"))[0]
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                          "stream=start_time", "-of", "csv=p=0", ts],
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


CHECKS = {
    "progress_sd": lambda c, w: check_replay_progress(c, w, "SD", "progress_sd", 120.0),
    "progress_hd": lambda c, w: check_replay_progress(c, w, "HD", "progress_hd", 120.0),
    "radio": check_radio,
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
    names = sys.argv[3:] or list(CHECKS)
    video = os.path.join(work, "video")
    os.makedirs(work, exist_ok=True)
    if not glob.glob(os.path.join(video, "Radio", "*.rec", "index")):
        subprocess.check_call([os.path.join(HERE, "vdr", "make_recordings.sh"), video, "120"])
    global VDR_VERSION
    version = subprocess.run(["vdr", "--version"], capture_output=True,
                             text=True).stdout.splitlines()[0]
    VDR_VERSION = re.search(r"\((\d+\.\d+)", version).group(1)
    print(version, "with", PLUGIN)
    for name in names:
        start_vdr(work, video)
        try:
            CHECKS[name](client, work)
        finally:
            stop_vdr(work)
    print("%d failed, %d known failures" % (len(failures), len(known_failures)))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
