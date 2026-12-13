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

Usage: run_integration.py <vdr-mpvfe binary> [media dir]
"""

import json
import os
import re
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def fail(msg):
    print("FAIL:", msg)
    sys.exit(1)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    client = os.path.abspath(sys.argv[1])
    work = tempfile.mkdtemp(prefix="vdrfe-it-")
    media = sys.argv[2] if len(sys.argv) > 2 else os.path.join(work, "media")
    if not os.path.exists(os.path.join(media, "hd.ts")):
        subprocess.check_call([os.path.join(HERE, "gen_media.sh"), media, "15"],
                              stdout=subprocess.DEVNULL)
    osd_dir = os.path.join(work, "osd")
    os.makedirs(osd_dir)
    port_file = os.path.join(work, "port")
    mock_log = os.path.join(work, "mock.log")
    client_log = os.path.join(work, "client.log")

    mock = subprocess.Popen([sys.executable, "-I", os.path.join(HERE, "mockvdr.py"),
                             os.path.join(media, "hd.ts"), os.path.join(media, "sd.ts"),
                             "--port", "0", "--port-file", port_file, "--log", mock_log,
                             "--quiet"], stderr=subprocess.DEVNULL)
    try:
        for _ in range(100):
            if os.path.exists(port_file) and open(port_file).read().strip():
                break
            time.sleep(0.05)
        port = open(port_file).read().strip()
        keys = "m,DOWN,ENTER,sleep:3000,PGUP,sleep:3000,a,sleep:2000,ESC"
        with open(client_log, "w") as log:
            rc = subprocess.call([client, "127.0.0.1:" + port, "--vo=null", "--ao=null",
                                  "-vv", "--no-reconnect", "--exit-after", "12",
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
            "KEY XKeySym a", "KEY XKeySym Escape"]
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
    for r in restarts[-2:]:  # the two channel switches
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

    errors = [msg for t, msg in ts if msg.startswith("connection lost") or
              "protocol error" in msg or "decode failed" in msg]
    if errors:
        fail("errors in client log: %s" % errors[:3])
    print("PASS")


if __name__ == "__main__":
    main()
