#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Give the second slice of every H.264 picture a PES of its own.

Interlaced HD broadcasts code a picture as two fields (PAFF), one PES per
field, the second 20 ms (1800 ticks) after the first; VDR's index counts
the pair as one frame and hands both PES out together. No encoder here
writes field pictures, so the test bench gets the same layout from a
25 fps stream with two slices per picture: the second slice moves into a
PES of its own with PTS and DTS 1800 later.

  split_slices.py FILE.ts     (rewritten in place)

The video PES is written out at the place of its last TS packet, so it
stays between the PAT/PMT before it and the next ones (VDR's index starts
a frame at the PAT); a PCR it carried goes into its first packet.
"""
import os
import sys

TS = 188


def ts_payload(p):
    """(payload offset, adaptation field bytes or b"") of a TS packet."""
    afc = (p[3] >> 4) & 3
    if afc == 2:
        return TS, p[4:5 + p[4]]
    if afc == 3:
        return 5 + p[4], p[4:5 + p[4]]
    return 4, b""


def pcr_of(adapt):
    """The 6 PCR bytes of an adaptation field, or None."""
    if len(adapt) >= 8 and adapt[0] >= 7 and adapt[1] & 0x10:
        return adapt[2:8]
    return None


def read_ts(b):
    return ((b[0] & 0x0e) << 29) | (b[1] << 22) | ((b[2] & 0xfe) << 14) | (b[3] << 7) | (b[4] >> 1)


def write_ts(prefix, ts):
    ts &= (1 << 33) - 1
    return bytes([(prefix << 4) | ((ts >> 29) & 0x0e) | 1, (ts >> 22) & 0xff,
                  ((ts >> 14) & 0xfe) | 1, (ts >> 7) & 0xff, ((ts << 1) & 0xfe) | 1])


def split_point(es):
    """Offset of the start code of the first slice NAL that does not start
    the picture (first_mb_in_slice > 0), or None."""
    i = 0
    while True:
        i = es.find(b"\x00\x00\x01", i)
        if i < 0 or i + 4 >= len(es):
            return None
        nal_type = es[i + 3] & 0x1f
        # first_mb_in_slice is ue(v): 0 is the single bit 1
        if nal_type in (1, 5) and not es[i + 4] & 0x80:
            return i - 1 if i > 0 and es[i - 1] == 0 else i
        i += 3


def split_pes(pes):
    """[pes] or [first, second] with the second slice in a PES of its own."""
    if pes[:3] != b"\x00\x00\x01" or len(pes) < 9:
        return [pes]
    flags, hlen = pes[7] >> 6, pes[8]
    es = pes[9 + hlen:]
    cut = split_point(es)
    if flags < 2 or cut is None or cut == 0:
        return [pes]
    head = bytearray(pes[:9 + hlen])
    head[4] = head[5] = 0  # unbounded, as broadcast video PES
    second = bytearray(head)
    pts = read_ts(pes[9:14])
    second[9:14] = write_ts(3 if flags == 3 else 2, pts + 1800)
    if flags == 3:
        second[14:19] = write_ts(1, read_ts(pes[14:19]) + 1800)
    return [bytes(head) + es[:cut], bytes(second) + es[cut:]]


def packetize(pid, pes, cc, pcr):
    """TS packets for one PES; returns (packets, next continuity counter)."""
    out, first = [], True
    while first or pes:
        # adaptation field content (after its length byte), or None
        af = bytes([0x10]) + pcr if first and pcr else None
        room = 184 - (1 + len(af) if af is not None else 0)
        if len(pes) < room:  # stuffing fills the last packet
            short = room - len(pes)
            if af is None:
                af = b"" if short == 1 else bytes([0]) + b"\xff" * (short - 2)
            else:
                af += b"\xff" * short
        head = bytes([0x47, (0x40 if first else 0) | (pid >> 8), pid & 0xff])
        if af is None:
            head += bytes([0x10 | cc])
        else:
            head += bytes([0x30 | cc, len(af)]) + af
        take = TS - len(head)
        out.append(head + pes[:take])
        pes = pes[take:]
        cc = (cc + 1) & 15
        first = False
    return out, cc


def main():
    path = sys.argv[1]
    data = open(path, "rb").read()
    pkts = [data[i:i + TS] for i in range(0, len(data) - TS + 1, TS)]
    # the video PID: the first PES with a video stream id
    vpid = None
    for p in pkts:
        off, _ = ts_payload(p)
        if p[1] & 0x40 and off < TS - 4 and p[off:off + 3] == b"\x00\x00\x01" and \
                p[off + 3] & 0xf0 == 0xe0:
            vpid = ((p[1] & 0x1f) << 8) | p[2]
            break
    if vpid is None:
        sys.exit("no video PES")
    # the packets of each video PES
    groups, cur = [], None
    for i, p in enumerate(pkts):
        if ((p[1] & 0x1f) << 8 | p[2]) != vpid:
            continue
        if p[1] & 0x40:
            cur = []
            groups.append(cur)
        if cur is not None:
            cur.append(i)
    last_of = {g[-1]: g for g in groups}
    in_group = {i for g in groups for i in g}
    out, cc, split = [], 0, 0
    for i, p in enumerate(pkts):
        if i not in in_group:
            out.append(p)
            continue
        g = last_of.get(i)
        if g is None:
            continue
        pes, pcr = b"", None
        for j in g:
            off, adapt = ts_payload(pkts[j])
            pcr = pcr or pcr_of(adapt)
            pes += pkts[j][off:]
        parts = split_pes(pes)
        split += len(parts) - 1
        for n, part in enumerate(parts):
            packets, cc = packetize(vpid, part, cc, pcr if n == 0 else None)
            out.extend(packets)
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(b"".join(out))
    os.replace(tmp, path)
    print("%s: %d of %d pictures split" % (path, split, len(groups)))


if __name__ == "__main__":
    main()
