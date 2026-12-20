#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""End-to-end tests against a real VDR with the xineliboutput plugin.

Runs inside the test container (testbench/vdr/Containerfile), started by
testbench/vdr/run.sh: generates recordings, starts a headless VDR, plays
them with the headless client and checks what the client shows and what
VDR's progress display says.

    run_vdr_tests.py CLIENT WORKDIR [check ...]

Checks listed in KNOWN fail today for reasons on the server side; they
are reported but do not fail the run (set VDRFE_STRICT=1 to make them).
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

# check name -> why it fails today
KNOWN = {
    "progress_sd": "VDR keeps the PTS of only 1024 frames (cPtsIndex); this 1 Mbit/s "
                   "recording has 4.9 MB of them, less than the plugin queue, sockets and "
                   "client buffer hold, so VDR shows its oldest frame, far ahead "
                   "(docs/lessons.md, docs/server-plugin.md PACE)",
    "progress_hd": "same 1024-frame limit: 50 fps at 4 Mbit/s are 20 s and 10 MB "
                   "(passes with a 2 MiB client buffer)",
}

failures = []
known_failures = []


def fail(check, msg):
    if check in KNOWN and os.environ.get("VDRFE_STRICT") != "1":
        print("%s: KNOWN FAILURE: %s\n    (%s)" % (check, msg, KNOWN[check]))
        known_failures.append(check)
    else:
        print("%s: FAIL: %s" % (check, msg))
        failures.append(check)


def ok(check, msg):
    print("%s: ok (%s)" % (check, msg))
    if check in KNOWN:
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
    pts0 = pos[0][1] - 10.0  # first picture is at 0:00:10 of the recording (+- a GOP)
    errors = []
    for f in sorted(glob.glob(os.path.join(osd, "*.ppm"))):
        frac = progress_fraction(f)
        t = os.path.getmtime(f)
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


CHECKS = {
    "progress_sd": lambda c, w: check_replay_progress(c, w, "SD", "progress_sd", 120.0),
    "progress_hd": lambda c, w: check_replay_progress(c, w, "HD", "progress_hd", 120.0),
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
    if not glob.glob(os.path.join(video, "*", "*.rec", "index")):
        subprocess.check_call([os.path.join(HERE, "vdr", "make_recordings.sh"), video, "120"])
    print(subprocess.run(["vdr", "--version"], capture_output=True, text=True)
          .stdout.splitlines()[0])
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
