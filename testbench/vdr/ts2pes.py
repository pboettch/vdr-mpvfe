#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Turn a generated MPEG-2 TS recording into a recording in the format of
VDR before 1.7 (PES): NNN.vdr holds the PES packets of the video and audio
PIDs one after the other, index.vdr one 8 byte entry per video frame
(offset, frame type 1/2/3, file number, reserved), info.vdr and marks.vdr
as the TS recording's info and marks. Video PES packets longer than a PES
length field holds are split; the first part keeps the PTS/DTS.

    ts2pes.py TS-RECORDING-DIR PES-RECORDING-DIR
"""
import os
import struct
import sys

VIDEO_IDS = range(0xE0, 0xF0)


def ts_pes_packets(path):
    """(pid, PES packet bytes) of a transport stream, in stream order."""
    buf = {}
    order = []
    with open(path, "rb") as f:
        data = f.read()
    for i in range(0, len(data) - 187, 188):
        p = data[i:i + 188]
        if p[0] != 0x47:
            raise SystemExit("lost TS sync at %d" % i)
        pid = ((p[1] & 0x1F) << 8) | p[2]
        if pid in (0, 0x11, 0x1FFF) or not p[3] & 0x10:
            continue
        start = 4 + (1 + p[4] if p[3] & 0x20 else 0)
        payload = p[start:]
        if p[1] & 0x40:  # payload unit start: a new PES packet
            if buf.get(pid):
                order.append((pid, bytes(buf[pid])))
            buf[pid] = bytearray(payload)
        elif pid in buf:
            buf[pid] += payload
    for pid, b in buf.items():
        if b:
            order.append((pid, bytes(b)))
    return [(pid, b) for pid, b in order if b[:3] == b"\0\0\1"]


def split_pes(pes):
    """PES packets with a valid length field (at most 65535 bytes after it)."""
    sid = pes[3]
    hdr_len = pes[8]
    header, payload = pes[6:9 + hdr_len], pes[9 + hdr_len:]
    out = []
    first = True
    while payload or first:
        h = header if first else b"\x80\x00\x00"
        room = 65535 - len(h)
        piece, payload = payload[:room], payload[room:]
        out.append(b"\0\0\1" + bytes([sid]) + struct.pack(">H", len(h) + len(piece)) + h + piece)
        first = False
    return out


def picture_type(pes):
    """MPEG-2 picture_coding_type of the first picture in a PES packet."""
    i = pes.find(b"\0\0\1\0", 9 + pes[8])
    if i < 0 or i + 6 > len(pes):
        return 0
    return (pes[i + 5] >> 3) & 7


def main():
    src, dst = sys.argv[1], sys.argv[2]
    os.makedirs(dst, exist_ok=True)
    index = []
    with open(os.path.join(dst, "001.vdr"), "wb") as out:
        for pid, pes in ts_pes_packets(os.path.join(src, "00001.ts")):
            pieces = split_pes(pes)
            if pes[3] in VIDEO_IDS:
                t = picture_type(pes)
                if t:
                    index.append(struct.pack("<IBBH", out.tell(), t, 1, 0))
            for p in pieces:
                out.write(p)
    with open(os.path.join(dst, "index.vdr"), "wb") as f:
        f.write(b"".join(index))
    for name in ("info", "marks"):
        with open(os.path.join(src, name)) as a, open(os.path.join(dst, name + ".vdr"), "w") as b:
            b.write(a.read())
    print("%s: %d frames" % (dst, len(index)))


if __name__ == "__main__":
    main()
