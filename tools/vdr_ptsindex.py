#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""List the keyframes of a VDR TS recording with the PTS VDR stores for them.

Read-only. Run it on the VDR machine against a recording directory (the
`*.rec` directory with `index` and `00001.ts` ...). For each independent
frame whose video PTS lies in the given range (seconds, PTS / 90000) it
prints the index entry, file and offset, the video PTS and the PTS that
VDR's cDvbPlayer puts into its cPtsIndex: TsGetPts() takes the first PES
with a PTS in the frame data, of any PID, and VDR's PesHasPts() does not
check the start code. Useful to see whether VDR can find the frame the
frontend reported with GETSTC.

  vdr_ptsindex.py /video/Some/Recording/2012-04-06.08.59.32-0.rec 75058 75064
"""
import argparse
import os
import struct


def pts_at(e):
    return ((e[9] & 0x0e) << 29) | (e[10] << 22) | ((e[11] & 0xfe) << 14) | \
        (e[12] << 7) | (e[13] >> 1)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("recording", help="recording directory (*.rec)")
    ap.add_argument("start", type=float, help="first video PTS, seconds")
    ap.add_argument("end", type=float, help="last video PTS, seconds")
    a = ap.parse_args()

    with open(os.path.join(a.recording, "index"), "rb") as f:
        idx = f.read()
    # VDR >= 1.7 index entry: offset:40, reserved:7, independent:1, file number:16
    ents = []
    for i in range(0, len(idx) - 7, 8):
        v = struct.unpack("<Q", idx[i:i + 8])[0]
        ents.append((v & ((1 << 40) - 1), (v >> 47) & 1, v >> 48))

    files = {}

    def ts_file(n):
        if n not in files:
            files[n] = open(os.path.join(a.recording, "%05d.ts" % n), "rb")
        return files[n]

    for i, (off, indep, num) in enumerate(ents):
        if not indep:
            continue
        nxt = ents[i + 1] if i + 1 < len(ents) else None
        length = (nxt[0] - off) if nxt and nxt[2] == num else 188 * 200
        fh = ts_file(num)
        fh.seek(off)
        b = fh.read(min(length, 188 * 400))
        vdr = vid = None
        first = []
        for o in range(0, len(b) - 187, 188):
            p = b[o:o + 188]
            if p[0] != 0x47 or not p[1] & 0x40:
                continue
            pid = ((p[1] & 0x1f) << 8) | p[2]
            h = 4 + (1 + p[4] if p[3] & 0x20 else 0)
            e = p[h:]
            if len(first) < 4:
                first.append(hex(pid))
            if len(e) <= 13:
                continue
            if vdr is None and (e[7] & 0x80) and e[8] >= 5:  # VDR's PesHasPts
                vdr = (pts_at(e), pid)
            if vid is None and e[0] == 0 and e[1] == 0 and e[2] == 1 and \
                    (e[3] & 0xf0) == 0xe0 and (e[7] & 0x80) and e[8] >= 5:
                vid = pts_at(e)
        if vid is None or not a.start <= vid / 90000.0 <= a.end:
            continue
        print("index %d file %d offset %d length %d video %.2f vdr %s (pid %s) first pids %s" % (
            i, num, off, length, vid / 90000.0,
            "%.2f" % (vdr[0] / 90000.0) if vdr else None,
            hex(vdr[1]) if vdr else None, " ".join(first)))


if __name__ == "__main__":
    main()
