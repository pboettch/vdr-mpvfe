#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Mock vdr-plugin-xineliboutput server for testing vdr-mpvfe without a VDR.

It speaks the xineliboutput network protocol (control + TCP data channel),
streams MPEG-TS files in real time like VDR's live TV, forwards only the
selected audio track (like VDR), and draws a small OSD menu that reacts to
the keys the client sends.

    testbench/gen_media.sh media
    testbench/mockvdr.py media/hd.ts media/sd.ts

Keys (XKeySym names as sent by vdr-sxfe / vdr-mpvfe, or direct VDR keys):
    m / Menu        toggle the menu          Up, Down, Return / Ok  navigate
    Prior / Next    channel up / down        p / Pause              pause
    a / Audio       next audio track         i / Info               info bar
    1 / 3           skip back / forward (--skip; when paused: still picture)
    F2 / F3         Green / Yellow: skip back / forward and play
    9               jump to the next cut mark (--last-mark): a still picture,
                    as with VDR's default "Pause on mark jump"
Every received message is logged as a JSON line (--log) for automated tests.

--ext behaves like the mpvfe server plugin (plugin/, docs/server-plugin.md)
instead of xineliboutput: the greeting offers EXT, a client asking for
CLOCK reports its picture, and position requests are answered from those
reports, without GETSTC (PACE is not offered), and a client that connects
while an OSD is open gets all of it (without --ext: none of it, as
xineliboutput sends only what a true color OSD redraws next).
"""

import argparse
import json
import os
import queue
import socket
import struct
import subprocess
import sys
import threading
import time

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # OSD drawing needs Pillow
    Image = None

GREETING = "VDR-2.6.9 xineliboutput-2.3.0 OSDSTREAM READY"
GREETING_EXT = "VDR-2.6.9 xineliboutput-2.3.0 mpvfe-mock OSDSTREAM READY EXT"

# The mpvfe plugin's answer before the first picture of a stream is shown:
# this far before the first frame handed out (StreamClock::kBeforeFirst)
BEFORE_FIRST = 2 * 90000

# Fast rewind into the start of a recording: when VDR reads the first frame,
# this many pictures are still in its buffer. They get out at DRIP_BYTES per
# DRIP_PERIOD, about 4 s per test I-frame, as the real HD I-frames did.
DRIP_PICTURES = 3
DRIP_BYTES = 188 * 8
DRIP_PERIOD = 0.2

# VDR's read-ahead in normal play (cDvbPlayer's ring buffer holds up to 2.5 MB)
PLAYER_BUF = 1500000

CONFIG_LINES = [
    "NOVIDEO 0", "LIVE 1", "TRICKSPEED -1", "VOLUME 100", "DEINTERLACE tvtime",
    "AUDIODELAY 0", "AUDIOCOMPRESSION 100", "AUDIOSURROUND 0", "SPEAKERS 12",
    "EQUALIZER 0 0 0 0 0 0 0 0 0 0", "POST tvtime On method=Vertical",
    "OVERSCAN 0", "VIDEO_PROPERTIES -1 -1 -1 -1 -1 -1 0", "SCR Sync 90000",
    "HDMODE 1", "CONFIG END", "CLEAR",
]

OSD_W, OSD_H = 1280, 720

# osd_command_t ids
OSD_Size, OSD_Close, OSD_Commit, OSD_Set_HDMV, OSD_Set_ARGBRLE = 1, 5, 7, 10, 13


# --------------------------------------------------------------- RLE encoders

def _len_bytes(flag, n):
    if n < 64:
        return bytes([flag | n])
    return bytes([flag | 0x40 | ((n >> 8) & 0x3f), n & 0xff])


def encode_argb_rle(px, w, h):
    """px: list of 0xAARRGGBB ints, row major. Returns (bytes, num_rle)."""
    out = bytearray()
    num = 0
    for y in range(h):
        row = px[y * w:(y + 1) * w]
        color, run = row[0], 1
        def put(c, n):
            nonlocal num
            num += 1
            if (c >> 24) and n == 1:
                out.extend(struct.pack(">I", c))
            elif not (c >> 24):
                out.append(0)
                out.extend(_len_bytes(0, n))
            else:
                out.append(0)
                out.extend(_len_bytes(0x80, n))
                out.extend(struct.pack(">I", c))
        for x in range(1, w):
            p = row[x]
            if (p == color or not ((p | color) >> 24)) and run < 0x3fff:
                run += 1
            else:
                put(color, run)
                color, run = p, 1
        if color >> 24:
            put(color, run)
        put(0, 0)
    return bytes(out), num


def osd_header(cmd, wnd=0, x=0, y=0, w=0, h=0, datalen=0, num_rle=0,
               has_data=False, colors=0, has_pal=False, flags=0, layer=0):
    return struct.pack(">BBBBqIHHHHIIQIQHHHHBB", 62, cmd, wnd, layer, 0, 0, x, y, w, h,
                       datalen, num_rle, 1 if has_data else 0, colors,
                       1 if has_pal else 0, 0, 0, 0, 0, flags, 0)


# --------------------------------------------------------------- media

def probe_rate(path):
    """Bytes per second of a constant-mux-rate transport stream."""
    try:
        d = float(subprocess.check_output(
            ["ffprobe", "-v", "error", "-show_entries", "format=duration",
             "-of", "default=nw=1:nk=1", path]).decode().strip())
        return os.path.getsize(path) / d
    except Exception:
        return 500000.0


class Channel:
    def __init__(self, path, number):
        self.path = path
        self.number = number
        self.name = os.path.splitext(os.path.basename(path))[0].upper()
        self.rate = probe_rate(path)
        with open(path, "rb") as f:
            self.data = f.read()
        self.data = self.data[:len(self.data) // 188 * 188]
        self.audio_pids = []
        self.dolby_pids = set()  # AC-3 and E-AC-3
        self.video_pid = None
        self.header = b""
        self._scan()
        self.keyframes = self._keyframes()  # [(pts, file offset)]

    def _scan(self):
        pat = pmt = None
        pmt_pid = None
        for off in range(0, min(len(self.data), 188 * 5000), 188):
            pkt = self.data[off:off + 188]
            pid = ((pkt[1] & 0x1f) << 8) | pkt[2]
            pusi = pkt[1] & 0x40
            if pid == 0 and pusi and pat is None:
                pat = pkt
                p = 5 + pkt[4]
                pmt_pid = ((pkt[p + 10] & 0x1f) << 8) | pkt[p + 11]
            elif pmt_pid is not None and pid == pmt_pid and pusi and pmt is None:
                pmt = pkt
                p = 5 + pkt[4]
                seclen = ((pkt[p + 1] & 0x0f) << 8) | pkt[p + 2]
                end = p + 3 + seclen - 4
                pil = ((pkt[p + 10] & 0x0f) << 8) | pkt[p + 11]
                q = p + 12 + pil
                while q + 5 <= end:
                    st = pkt[q]
                    epid = ((pkt[q + 1] & 0x1f) << 8) | pkt[q + 2]
                    eil = ((pkt[q + 3] & 0x0f) << 8) | pkt[q + 4]
                    descs = pkt[q + 5:q + 5 + eil]
                    tags = set()
                    while len(descs) >= 2:
                        tags.add(descs[0])
                        descs = descs[2 + descs[1]:]
                    if st in (0x03, 0x04, 0x0f, 0x11, 0x81, 0x87, 0x06):
                        self.audio_pids.append(epid)
                        if st in (0x81, 0x87) or tags & {0x6a, 0x7a}:
                            self.dolby_pids.add(epid)
                    elif st in (0x01, 0x02, 0x1b, 0x24) and self.video_pid is None:
                        self.video_pid = epid
                    q += 5 + eil
            if pat and pmt:
                break
        self.header = (pat or b"") + (pmt or b"")


    def _keyframes(self):
        """Positions and PTS of the keyframes (VDR's index file)."""
        try:
            out = subprocess.check_output(
                ["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                 "packet=pts,pos,flags", "-of", "csv=p=0", self.path]).decode()
        except Exception:
            return []
        kf = []
        for line in out.split():
            f = line.split(",")
            if len(f) >= 3 and "K" in f[2] and f[0] != "N/A" and f[1] != "N/A":
                kf.append((int(f[0]), int(f[1]) // 188 * 188))
        return kf

    def iframe(self, i):
        """TS packets of keyframe i, video only (what VDR sends in trick play)."""
        out = bytearray()
        off = self.keyframes[i][1]
        while off + 188 <= len(self.data):
            pkt = self.data[off:off + 188]
            pid = ((pkt[1] & 0x1f) << 8) | pkt[2]
            if pid == self.video_pid:
                if pkt[1] & 0x40 and out:
                    break
                out += pkt
            off += 188
        return bytes(out)


# --------------------------------------------------------------- server

class Client:
    def __init__(self, cid, sock, addr):
        self.id = cid
        self.ctrl = sock
        self.addr = addr
        self.data = None
        self.lock = threading.Lock()
        self.config_ok = False
        self.argb = False
        self.ext_clock = False  # --ext: the client reports its picture (CLOCK)

    def send(self, line):
        self.send_raw((line + "\r\n").encode())

    def send_raw(self, b):
        with self.lock:
            try:
                self.ctrl.sendall(b)
            except OSError:
                pass


class MockVdr:
    def __init__(self, args):
        self.args = args
        self.channels = [Channel(p, i + 1) for i, p in enumerate(args.media)]
        self.cur = 0
        self.audio_idx = 0
        self.pick_dolby()
        self.clients = {}
        self.next_id = 0
        self.lock = threading.RLock()
        self.pos = 0              # stream position (bytes sent on the data stream)
        self.paused = False
        # --last-mark: VDR 2.8 with "Pause at last mark" (or "Skip edited
        # parts"): from reading the frame at the last mark until it is on
        # screen, the player asks for the STC on every turn of its loop
        self.mark = None          # (pts, offset) of the mark, first channel
        self.mark_armed = None    # (time, bytes sent) when the mark was read
        self.mark_done = False
        self.mark_polls = 0
        self.end_pts = None       # VDR's EndPts: the PTS of the mark's frame
        if args.last_mark is not None:
            kf = self.channels[0].keyframes
            self.mark = min(kf, key=lambda k: abs(k[0] - kf[0][0] - args.last_mark * 90000))
            # A mark set by the editor is any frame; VDR shows (and resumes
            # at) the I-frame after it, but EndPts is that frame's first
            # PTS, a B-frame shown before the I-frame (measured: 4 frames).
            self.end_pts = self.mark[0] - 4 * 3600
        self.menu_open = False
        self.menu_sel = 0
        self.menu_items = ["Channel up", "Channel down", "Pause / play",
                           "Next audio track", "Close menu"]
        self.info_until = 0
        self.token = 0
        self.log_file = open(args.log, "a") if args.log else None
        self.stop = False
        self._switched = False
        self.offset = 0           # read position in the current channel file
        self.trick = 0            # 0 = normal play, +1 fast forward, -1 fast rewind
        self.trick_idx = 0
        self.trick_eof = False    # rewind reached the first keyframe
        self.played = set()       # keyframes handed out in this trick run (VDR's cPtsIndex)
        self.drip = b""           # pictures still in VDR's buffer at the start
        self.drip_starts = []     # (offset in drip, keyframe index)
        self.drip_pos = 0
        self.stc_event = threading.Event()
        self.last_stc = None
        # VDR's main thread: key actions and the progress display's position
        # requests run one after the other, never interleaved
        self.main = threading.RLock()
        # --ext (mpvfe plugin): the stream generation is the position of
        # the last DISCARD; CLOCK reports of other generations are dropped
        self.gen = 0
        self.clock = None         # (pts, speed in 1/1000, monotonic time) of this generation
        self.clock_last = None    # position at the last flush
        self.gen_first_pts = None  # first video frame handed out since the flush
        self.poll_until = 0
        # replay positioning (cDvbPlayer): cPtsIndex holds the frames handed
        # to the device since the last Empty(), as (32 bit PTS, keyframe);
        # VDR hands frames out as fast as the client takes them, so after a
        # jump it runs --read-ahead seconds ahead of the picture
        self.pts_index = []
        self.last_found = 0
        self.still = False        # pmStill: one picture shown (paused + skip)
        self.still_idx = 0
        self.burst = 0.0          # seconds to send at once (read-ahead)
        self.hold_until = 0.0     # no stream data before this time (Stop)
        self.header_due = False   # PAT/PMT held back with the data
        # after Empty() VDR's first frame reaches the client only together
        # with the next one (seen with Play at the last cut mark, VDR 2.8.4):
        # the first chunk after Play from a still waits for the second
        self.hold_first = False
        self.held = b""
        self.data_queue = None
        if args.data_lag_ms > 0:
            self.data_queue = queue.Queue()
            threading.Thread(target=self.data_sender, daemon=True).start()

    # ---------------------------------------------------------- logging
    def event(self, kind, **kw):
        rec = {"t": round(time.time(), 3), "ev": kind}
        rec.update(kw)
        line = json.dumps(rec)
        if self.log_file:
            self.log_file.write(line + "\n")
            self.log_file.flush()
        if not self.args.quiet:
            print(line, flush=True)

    # ---------------------------------------------------------- network
    def serve(self):
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((self.args.bind, self.args.port))
        srv.listen(8)
        port = srv.getsockname()[1]
        self.event("listening", port=port)
        if self.args.port_file:
            with open(self.args.port_file, "w") as f:
                f.write(str(port))
        threading.Thread(target=self.streamer, daemon=True).start()
        threading.Thread(target=self.osd_timer, daemon=True).start()
        if self.args.drop_after:
            threading.Thread(target=self.drop_clients, daemon=True).start()
        if self.args.progress_poll_ms:
            threading.Thread(target=self.progress_poller, daemon=True).start()
        while not self.stop:
            sock, addr = srv.accept()
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            threading.Thread(target=self.handle_conn, args=(sock, addr), daemon=True).start()

    def handle_conn(self, sock, addr):
        f = sock.makefile("rb")
        first = f.readline().decode(errors="replace").strip()
        if first == "CONTROL":
            with self.lock:
                cid = self.next_id
                self.next_id += 1
                c = Client(cid, sock, addr)
                self.clients[cid] = c
            c.send(GREETING_EXT if self.args.ext else GREETING)
            c.send("CLIENT-ID %d" % cid)
            self.event("control", client=cid, addr=addr[0])
            self.control_loop(c, f)
        elif first.startswith("DATA "):
            cid = int(first.split()[1])
            with self.lock:
                c = self.clients.get(cid)
            if not c:
                sock.sendall(b"TCP: Error in request (ClientId).\r\n")
                sock.close()
                return
            sock.sendall(b"DATA\r\n")
            ch = self.channels[self.cur]
            hdr = ch.header
            sock.sendall(struct.pack(">QIB", 0, len(hdr), 0) + hdr)
            c.data = sock
            self.event("data", client=cid, request=first)
        else:
            self.event("unknown_connection", line=first)
            sock.close()

    def control_loop(self, c, f):
        rtt = self.args.rtt_ms / 1000.0
        if rtt <= 0:
            while True:
                line = f.readline()
                if not line or not self.control_line(c, line):
                    break
        else:
            # a slow link (WireGuard, DSL): every line takes effect `rtt` after
            # it arrived, so each GETSTC costs a round trip; lines in flight
            # still follow each other closely
            q = queue.Queue()

            def handler():
                while True:
                    t, line = q.get()
                    if line is None:
                        return
                    d = t + rtt - time.monotonic()
                    if d > 0:
                        time.sleep(d)
                    if not self.control_line(c, line):
                        return
            th = threading.Thread(target=handler, daemon=True)
            th.start()
            while True:
                line = f.readline()
                if not line:
                    break
                q.put((time.monotonic(), line))
            q.put((0, None))
            th.join()
        self.event("disconnect", client=c.id)
        with self.lock:
            self.clients.pop(c.id, None)
        for s in (c.ctrl, c.data):
            try:
                s and s.close()
            except OSError:
                pass

    def control_line(self, c, line):
        """Handles one control line; False on CLOSE."""
        line = line.decode(errors="replace").rstrip("\r\n")
        if not line.startswith(("STC ", "CLOCK ")):
            self.event("recv", client=c.id, line=line)
        if line == "CONFIG":
            for l in CONFIG_LINES:
                if l.startswith("LIVE"):
                    l = "LIVE 0" if self.mark or self.args.replay else "LIVE 1"
                if l.startswith("TRICKSPEED"):
                    l = "TRICKSPEED %d" % (0 if self.paused else -1)
                c.send(l)
            if c.ext_clock:
                c.send("CLOCKGEN %d" % self.gen)
            c.config_ok = True
            # A client that connects while an OSD is open: xineliboutput
            # re-sends only the dirty pixmaps of a true color OSD (usually
            # none: Close with the refresh flag and Size, no picture), the
            # mpvfe plugin all of it.
            self.refresh_osd(c, picture=self.args.ext)
        elif line == "EXT" or line.startswith("EXT "):
            on = []
            if self.args.ext and "CLOCK" in line.split()[1:]:
                c.ext_clock = True
                on.append("CLOCK")
            c.send(" ".join(["EXT"] + on))
        elif line.startswith("CLOCK "):
            try:
                gen, pts, speed, age = (int(v) for v in line.split()[1:5])
            except ValueError:
                return True
            with self.lock:
                current = c.ext_clock and gen == self.gen
                if current:
                    self.clock = (pts, speed, time.monotonic() - age / 1e6)
            self.event("clock", gen=gen, pts=pts, speed=speed, current=current)
        elif line.startswith("INFO ARGBOSD"):
            c.argb = True
        elif line.startswith("KEY "):
            self.on_key(line[4:].strip())
        elif line.startswith("STC "):
            try:
                self.last_stc = int(line[4:])
            except ValueError:
                self.last_stc = None
            self.event("stc", value=self.last_stc, trick=self.trick)
            self.stc_event.set()
        elif line == "CLOSE":
            return False
        return True

    def broadcast(self, line):
        with self.lock:
            for c in list(self.clients.values()):
                if c.config_ok:
                    c.send(line)

    def send_data(self, pos, payload, sid=0):
        if self.data_queue is not None:
            # --data-lag-ms: the data connection runs behind the control one
            self.data_queue.put((time.monotonic() + self.args.data_lag_ms / 1000.0,
                                 pos, payload, sid))
            return
        self.send_data_now(pos, payload, sid)

    def data_sender(self):
        while True:
            t, pos, payload, sid = self.data_queue.get()
            d = t - time.monotonic()
            if d > 0:
                time.sleep(d)
            self.send_data_now(pos, payload, sid)

    def send_data_now(self, pos, payload, sid=0):
        hdr = struct.pack(">QIB", pos, len(payload), sid)
        with self.lock:
            clients = list(self.clients.values())
        for c in clients:
            if c.data is None:
                continue
            try:
                c.data.sendall(hdr + payload)
            except OSError:
                c.data = None

    # ---------------------------------------------------------- stream
    def clear(self):
        """Like cXinelibThread::Clear(): DISCARD on control + data channel."""
        msg = "DISCARD %d 0" % self.pos
        with self.lock:
            if self.clock:
                self.clock_last = self.clock_stc()
            self.gen = self.pos
            self.clock = None
            self.gen_first_pts = None
        self.broadcast(msg)
        self.send_data(0xffffffffffffffff, (msg + "\r\n").encode() + b"\0", sid=0xff)

    def streamer(self):
        chunk = 188 * 40  # about one frame of the HD test channel
        t_next = time.monotonic()
        while not self.stop:
            if self.mark_armed and not self.mark_done and not self.trick and not self.paused:
                # VDR 2.8: PtsDiff(DeviceGetSTC(), EndPts) on every turn of
                # the player loop, i.e. one round trip per frame played
                stc = self.get_stc(0.5)
                self.mark_polls += 1
                if stc is not None and stc >= self.end_pts:
                    t0, sent0 = self.mark_armed
                    self.mark_done = True
                    self.paused = True  # DeviceFreeze()
                    self.broadcast("TRICKSPEED 0")
                    elapsed = max(time.time() - t0, 0.001)
                    self.event("last_mark_pause", stc=stc, polls=self.mark_polls,
                               elapsed=round(elapsed, 2),
                               rate=round((self.pos - sent0) / elapsed / self.channels[0].rate, 2))
                    continue
            with self.lock:
                ch = self.channels[self.cur]
                if self._switched:
                    self.offset = 0
                    self._switched = False
                if self.trick and self.trick_eof:
                    # VDR at the start of a recording: the pictures it had
                    # read ahead trickle out (see rewind_eof)
                    data = self.drip[self.drip_pos:self.drip_pos + DRIP_BYTES]
                    if data:
                        end = self.drip_pos + len(data)
                        for off, i in self.drip_starts:
                            if self.drip_pos <= off < end:
                                self.played.add(i)
                        self.drip_pos = end
                        self.send_data(self.pos, data)
                        self.pos += len(data)
                    data = b""
                    wait = DRIP_PERIOD
                elif self.trick < 0 and self.trick_idx <= DRIP_PICTURES:
                    # VDR has read the first frame: from now on it polls the
                    # STC on every turn of its loop, and the pictures still
                    # in its buffer get out only slowly
                    self.drip, self.drip_starts, self.drip_pos = b"", [], 0
                    for i in range(self.trick_idx, -1, -1):
                        self.drip_starts.append((len(self.drip), i))
                        self.drip += ch.iframe(i)
                    self.trick_eof = True
                    threading.Thread(target=self.rewind_eof, daemon=True).start()
                    data = b""
                    wait = 0.02
                elif self.trick:
                    # one I-frame every 250 ms, in trick direction, no audio
                    data = ch.iframe(self.trick_idx)
                    if self.gen_first_pts is None:
                        self.gen_first_pts = ch.keyframes[self.trick_idx][0]
                    self.played.add(self.trick_idx)
                    self.send_data(self.pos, data)
                    self.pos += len(data)
                    nxt = self.trick_idx + self.trick
                    if 0 <= nxt < len(ch.keyframes):
                        self.trick_idx = nxt
                    data = b""
                    wait = 0.25
                elif self.paused or self.still or time.monotonic() < self.hold_until:
                    data = b""
                    wait = 0.02
                else:
                    if self.burst:
                        t_next = time.monotonic() - self.burst
                        self.burst = 0.0
                    if self.header_due:
                        self.header_due = False
                        self.send_data(self.pos, ch.header)
                        self.pos += len(ch.header)
                    offset = self.offset
                    if (self.mark and self.cur == 0 and not self.mark_armed and
                            offset >= self.mark[1] - PLAYER_BUF):
                        # VDR has read the frame at the last mark
                        pts = max([k[0] for k in ch.keyframes if k[1] <= offset] or [0])
                        self.mark_armed = (time.time(), self.pos)
                        self.event("mark_armed", media_s=round((self.mark[0] - pts) / 90000, 2))
                    if offset >= len(ch.data):
                        offset = 0
                        self.clear()  # loop: behaves like a channel switch
                        self.send_data(self.pos, ch.header)
                        self.pos += len(ch.header)
                    data = ch.data[offset:offset + chunk]
                    for i, (kpts, koff) in enumerate(ch.keyframes):
                        if offset <= koff < offset + len(data):
                            self.pts_index.append((kpts & 0xffffffff, i))
                            if self.gen_first_pts is None:
                                self.gen_first_pts = kpts
                    offset += len(data)
                    self.offset = offset
                    apids = ch.audio_pids
                    if len(apids) > 1:
                        # forward only the selected audio track (like VDR)
                        sel = apids[self.audio_idx % len(apids)]
                        out = bytearray()
                        for i in range(0, len(data), 188):
                            pkt = data[i:i + 188]
                            pid = ((pkt[1] & 0x1f) << 8) | pkt[2]
                            if pid in apids and pid != sel:
                                continue
                            out += pkt
                        data = bytes(out)
                    if self.hold_first:
                        self.hold_first = False
                        self.held = data
                    else:
                        if self.held:
                            data, self.held = self.held + data, b""
                        self.send_data(self.pos, data)
                        self.pos += len(data)
            if not data:
                time.sleep(wait)
                t_next = time.monotonic()
                continue
            t_next += chunk / ch.rate
            delay = t_next - time.monotonic()
            if delay > 0:
                time.sleep(delay)
            elif delay < -1 - self.args.read_ahead:
                t_next = time.monotonic()

    def pick_dolby(self):
        """--dolby: VDR with "Use Dolby Digital" selects the channel's AC-3
        or E-AC-3 track, wherever the PMT lists it."""
        ch = self.channels[self.cur]
        if self.args.dolby:
            for i, pid in enumerate(ch.audio_pids):
                if pid in ch.dolby_pids:
                    self.audio_idx = i
                    break

    def stop_replay(self):
        """Stop: VDR ends the replay and starts live TV (a flush and the
        channel's PAT/PMT); its first stream data takes about a second
        (TV client: the next DISCARD 0.3 s later, data 0.9 s after it)."""
        with self.lock:
            ch = self.channels[self.cur]
            self.hold_until = time.monotonic() + 1.2
            self.clear()
            self.send_data(self.pos, ch.header)
            self.pos += len(ch.header)
        self.event("stop")

    def switch_channel(self, delta):
        with self.lock:
            self.cur = (self.cur + delta) % len(self.channels)
            self._switched = True
            ch = self.channels[self.cur]
            self.pick_dolby()
            self.clear()
            if time.monotonic() < self.hold_until:
                self.header_due = True  # with the first data, after the hold
            else:
                self.send_data(self.pos, ch.header)
                self.pos += len(ch.header)
        self.event("channel", number=ch.number, name=ch.name)
        self.info_until = time.time() + 3
        self.refresh_osd()

    # ---------------------------------------------------------- keys
    KEYS = {
        "XKeySym m": "Menu", "Menu": "Menu",
        "XKeySym Up": "Up", "Up": "Up", "XKeySym Down": "Down", "Down": "Down",
        "XKeySym Return": "Ok", "Ok": "Ok", "XKeySym Escape": "Back", "Back": "Back",
        "XKeySym BackSpace": "Back",
        "XKeySym Prior": "Channel+", "Channel+": "Channel+",
        "XKeySym Next": "Channel-", "Channel-": "Channel-",
        "XKeySym p": "Pause", "Pause": "Pause", "Play/Pause": "Pause",
        "XKeySym a": "Audio", "Audio": "Audio", "XKeySym i": "Info", "Info": "Info",
        "XKeySym XF86AudioForward": "FastFwd", "FastFwd": "FastFwd",
        "XKeySym XF86AudioRewind": "FastRew", "FastRew": "FastRew",
        "XKeySym XF86AudioPlay": "Play", "Play": "Play",
        "XKeySym XF86AudioStop": "Stop", "Stop": "Stop",
        "XKeySym 1": "1", "1": "1", "XKeySym 3": "3", "3": "3",
        "XKeySym F2": "Green", "Green": "Green", "XKeySym F3": "Yellow", "Yellow": "Yellow",
        "XKeySym 9": "9", "9": "9",
    }

    def in_main(self, fn, *args):
        """Runs a key action as VDR's main thread does, after the progress
        display's position request in progress, and not on the control
        reading thread (it may wait for an STC line)."""
        def run():
            with self.main:
                fn(*args)
        threading.Thread(target=run, daemon=True).start()

    def on_key(self, key):
        k = self.KEYS.get(key)
        self.event("key", key=key, vdr=k)
        if k == "Menu":
            self.menu_open = not self.menu_open
        elif k == "Back":
            self.menu_open = False
        elif k in ("Up", "Down") and self.menu_open:
            d = -1 if k == "Up" else 1
            self.menu_sel = (self.menu_sel + d) % len(self.menu_items)
        elif k == "Ok" and self.menu_open:
            item = self.menu_sel
            self.menu_open = item != 4 and self.menu_open
            [lambda: self.switch_channel(1), lambda: self.switch_channel(-1),
             self.toggle_pause, self.next_audio, lambda: None][item]()
        elif k == "Stop":
            self.in_main(self.stop_replay)
        elif k == "Channel+":
            self.switch_channel(1)
        elif k == "Channel-":
            self.switch_channel(-1)
        elif k == "Pause" and self.still:
            self.in_main(self.play)  # Pause() = Play()
        elif k == "Pause":
            self.toggle_pause()
        elif k in ("FastFwd", "FastRew"):
            self.in_main(self.start_trick, 1 if k == "FastFwd" else -1)
        elif k == "Play" and self.trick:
            self.in_main(self.resume_play)
        elif k == "Play" and (self.still or self.paused):
            self.in_main(self.play)
        elif k in ("1", "3", "Green", "Yellow") and not self.trick:
            fn = self.mark_move if k in ("1", "3") else self.skip_seconds
            self.in_main(fn, -1 if k in ("1", "Green") else 1)
        elif k == "9" and not self.trick:
            self.in_main(self.mark_jump)
        elif k == "Audio":
            self.next_audio()
        elif k == "Info":
            self.info_until = time.time() + 3
        self.refresh_osd()

    # ---------------------------------------------------------- trick play
    def progress_poller(self):
        """--progress-poll-ms: VDR's replay progress display asks for the
        position about every 100 ms while it is shown (GetFrameNumber), from
        another thread than the player, sharing the plugin's one STC future.
        It runs in VDR's main thread (cReplayControl::ShowProgress), so a
        key is handled only after the answer, never while one is on its way."""
        while not self.stop:
            time.sleep(self.args.progress_poll_ms / 1000.0)
            if any(c.config_ok for c in list(self.clients.values())):
                with self.main:
                    self.get_stc(0.3)

    def clock_stc(self):
        """--ext: the mpvfe plugin's GetSTC() (StreamClock::stc): the last
        report of this generation, extrapolated by its speed except in
        I-frame trick play and still mode; before the first report the
        first frame handed out (2 s before it outside I-frame mode), else
        the position at the flush minus 2 s."""
        with self.lock:
            iframes = bool(self.trick or self.still)
            if self.clock:
                pts, speed, t = self.clock
                if speed > 0 and not iframes:
                    pts += int((time.monotonic() - t) * 90 * speed)
                return pts & 0x1ffffffff
            if self.gen_first_pts is not None:
                return (self.gen_first_pts - (0 if iframes else BEFORE_FIRST)) & 0x1ffffffff
            if self.clock_last is not None:
                return (self.clock_last - BEFORE_FIRST) & 0x1ffffffff
            return None

    def get_stc(self, timeout=1.0):
        if self.args.ext and any(c.ext_clock and c.config_ok
                                 for c in list(self.clients.values())):
            # answered on the server, no round trip
            v = self.clock_stc()
            self.last_stc = v
            self.event("stc", value=v, trick=self.trick, source="clock")
            return v
        self.event("getstc")
        self.stc_event.clear()
        self.broadcast("GETSTC")
        if not self.stc_event.wait(timeout):
            return None
        return self.last_stc

    def start_trick(self, direction):
        """VDR: Empty() (flush, continuing at the frame nearest to the STC) +
        TrickSpeed -> xineliboutput sends DISCARD and "TRICKSPEED -12
        Backwards" (for both directions)."""
        stc = self.get_stc()
        with self.lock:
            ch = self.channels[self.cur]
            if not ch.keyframes or ch.video_pid is None:
                return
            idx = 0
            for i, (pts, off) in enumerate(ch.keyframes):
                if off <= self.offset:
                    idx = i
            if stc is not None and stc >= 0:
                idx = min(range(len(ch.keyframes)),
                          key=lambda i: abs(ch.keyframes[i][0] - stc))
            self.trick_idx = idx
            self.trick = direction
            self.trick_eof = False
            self.played = set()
            self.clear()
            self.broadcast("TRICKSPEED -12 Backwards")
        self.event("trick", direction=direction, pts=ch.keyframes[idx][0])

    def rewind_eof(self):
        """cDvbPlayer::Action at the start of a recording in fast rewind:
        poll the STC (in a tight loop) until it is at the first frame, or
        has not changed for 3 s, then Empty() + play from there. Like
        cPtsIndex::FindIndex, only pictures already handed out count.
        Meanwhile the pictures VDR had read ahead trickle out (DRIP_*): on
        the real server about 50 KB/s, 4 s per HD I-frame (2026-12-13)."""
        self.event("rewind_eof", pending=len(self.drip_starts))
        last, stuck, reason = None, None, None
        while not self.stop and self.trick < 0 and self.trick_eof:
            stc = self.get_stc(0.5)
            with self.lock:
                ch = self.channels[self.cur]
                idx = None
                newest = min(self.played) if self.played else None
                if stc is not None and stc >= 0 and self.played:
                    idx = min(sorted(self.played),
                              key=lambda i: abs(ch.keyframes[i][0] - stc))
            now = time.time()
            if stc != last:
                stuck = None
            elif stuck is None:
                stuck = now
            elif now - stuck > 3:
                reason = "stuck"
            last = stc
            if idx is not None and idx <= 0:
                reason = "first frame"
            if reason:
                self.event("rewind_eof_play", reason=reason, stc=stc, idx=idx,
                           newest=newest)
                self.resume_play()
                return
            time.sleep(0.01)

    def resume_play(self):
        """VDR: Empty() asks the STC and continues at the nearest frame."""
        stc = self.get_stc()
        with self.lock:
            ch = self.channels[self.cur]
            idx = self.trick_idx
            if stc is not None and stc >= 0:
                idx = min(range(len(ch.keyframes)),
                          key=lambda i: abs(ch.keyframes[i][0] - stc))
            self.trick = 0
            self.trick_eof = False
            self.broadcast("TRICKSPEED 1")
            self.clear()
            self.offset = ch.keyframes[idx][1]
            self.poll_until = time.time() + 2
        self.event("resume", stc=stc, pts=ch.keyframes[idx][0])

    # ---------------------------------------------------------- replay jumps
    def find_index(self, stc):
        """cPtsIndex::FindIndex: the frame handed out since the last
        Empty() whose 32 bit PTS is closest to the STC (with rollover);
        the last result when nothing was handed out."""
        if not self.pts_index:
            return self.last_found
        pts = (stc if stc is not None else 0) & 0xffffffff
        best, idx = None, self.last_found
        for p, i in self.pts_index:
            d = abs(p - pts)
            if d > 0x7fffffff:
                d = 0xffffffff - d
            if best is None or d < best:
                best, idx = d, i
        self.last_found = idx
        return idx

    def empty(self):
        """cDvbPlayer::Empty() -> cXinelibDevice::Clear(): TrickSpeed(-1)
        (TRICKSPEED 1 when paused), DISCARD, STILL 0."""
        self.pts_index = []
        self.hold_first, self.held = False, b""
        if self.paused or self.still:
            self.broadcast("TRICKSPEED 1")
        self.clear()
        self.broadcast("STILL 0")

    def keyframe_near(self, idx, seconds):
        """SkipFrames()/GetNextIFrame(): the keyframe `seconds` away, searching
        forward for a forward skip and backward for a backward one."""
        kf = self.channels[self.cur].keyframes
        target = kf[idx][0] + seconds * 90000
        if seconds > 0:
            later = [i for i, k in enumerate(kf) if k[0] >= target]
            return later[0] if later else idx
        earlier = [i for i, k in enumerate(kf) if k[0] <= target]
        return earlier[-1] if earlier else 0

    def mark_move(self, direction):
        """Keys 1 / 3 (kMarkSkipBack/Forward, adaptive skip with reset
        timeout 0): cReplayControl::MarkMove -> Goto(SkipFrames(n), !Play).
        Paused, Goto shows a still picture (cXinelibDevice::StillPicture)."""
        stc = self.get_stc()
        with self.lock:
            ch = self.channels[self.cur]
            cur = self.find_index(stc)
            idx = self.keyframe_near(cur, direction * self.args.skip)
            still = self.paused or self.still
            self.event("skip", key="1" if direction < 0 else "3", stc=stc, from_pts=ch.keyframes[cur][0],
                       to_pts=ch.keyframes[idx][0], still=still)
            self.empty()
            if still:
                self.still_picture(idx)
            else:
                self.offset = ch.keyframes[idx][1]
                self.burst = self.args.read_ahead
        if still:
            threading.Thread(target=self.check_still, daemon=True, args=(idx,)).start()

    def mark_jump(self):
        """Key 9 (kMarkJumpForward) with "Pause on mark jump" (VDR's
        default): cReplayControl::MarkJump -> Goto(mark, true), a still
        picture at the next mark. The only mark here is --last-mark (first
        channel). Reading the mark's frame again arms the polling again
        (VDR 2.8: AtLastMark, then EndPts), also after Play from the still."""
        stc = self.get_stc()
        with self.lock:
            ch = self.channels[self.cur]
            if not self.mark or self.cur != 0:
                return
            idx = [k[1] for k in ch.keyframes].index(self.mark[1])
            cur = self.find_index(stc)
            if cur >= idx:
                return
            self.event("mark_jump", stc=stc, from_pts=ch.keyframes[cur][0], to_pts=self.mark[0])
            self.empty()
            self.still_picture(idx)
            self.mark_armed = None
            self.mark_done = False
        threading.Thread(target=self.check_still, daemon=True, args=(idx,)).start()

    def still_picture(self, idx):
        """cXinelibDevice::StillPicture for a TS recording: ResumeOutput
        (TRICKSPEED 1), STILL 1, SYNC, the frame (PAT, PMT, video) three
        times with its PTS, then FLUSH; VDR puts the frame into cPtsIndex."""
        ch = self.channels[self.cur]
        self.broadcast("TRICKSPEED 1")
        self.broadcast("STILL 1")
        self.broadcast("SYNC")
        frame = ch.header + ch.iframe(idx)
        if self.gen_first_pts is None:
            self.gen_first_pts = ch.keyframes[idx][0]
        for _ in range(3):
            self.send_data(self.pos, frame)
            self.pos += len(frame)
        self.broadcast("FLUSH 60 %d 0" % self.pos)
        self.paused = False
        self.still = True
        self.still_idx = idx
        self.pts_index = [(ch.keyframes[idx][0] & 0xffffffff, idx)]

    def check_still(self, idx):
        """Not VDR: asks the client what it shows a while after a still."""
        time.sleep(1.5)
        stc = self.get_stc()
        self.event("still_shown", stc=stc, pts=self.channels[self.cur].keyframes[idx][0])

    def skip_seconds(self, direction):
        """Green / Yellow: cDvbPlayer::SkipSeconds -> Empty(), continue at
        the keyframe `--skip` seconds away and Play() (also when paused)."""
        stc = self.get_stc()
        with self.lock:
            ch = self.channels[self.cur]
            cur = self.find_index(stc)
            idx = self.keyframe_near(cur, direction * self.args.skip)
            self.event("skip", key="Green" if direction < 0 else "Yellow", stc=stc,
                       from_pts=ch.keyframes[cur][0], to_pts=ch.keyframes[idx][0], still=False)
            self.empty()
            self.paused = self.still = False
            self.offset = ch.keyframes[idx][1]
            self.burst = self.args.read_ahead

    def play(self):
        """Play (or Pause) while paused or showing a still: from a still,
        Empty() and continue after the still frame; DevicePlay sends
        TRICKSPEED 1 (StillPicture left the device's speed at 0)."""
        with self.lock:
            ch = self.channels[self.cur]
            if self.still:
                self.empty()
                self.still = False
                self.offset = ch.keyframes[self.still_idx][1]
                self.burst = self.args.read_ahead
                self.hold_first = True
                self.held = b""
            self.paused = False
            self.broadcast("TRICKSPEED 1")
        self.event("play")

    def toggle_pause(self):
        self.paused = not self.paused
        self.broadcast("TRICKSPEED %d" % (0 if self.paused else -1))
        self.event("pause", paused=self.paused)

    def next_audio(self):
        with self.lock:
            self.audio_idx += 1
            ch = self.channels[self.cur]
            pid = ch.audio_pids[self.audio_idx % len(ch.audio_pids)] if ch.audio_pids else None
        self.event("audio", pid=pid)

    def drop_clients(self):
        """--drop-after: close every connection once, like a lost link."""
        time.sleep(self.args.drop_after)
        with self.lock:
            clients = list(self.clients.values())
        self.event("drop", clients=[c.id for c in clients])
        for c in clients:
            for s in (c.ctrl, c.data):
                try:
                    s and s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

    # ---------------------------------------------------------- OSD
    def osd_timer(self):
        shown = False
        while not self.stop:
            # VDR's replay display asks for the position all the time
            if self.trick or time.time() < self.poll_until:
                self.in_main(self.get_stc)
            vis = time.time() < self.info_until
            if shown and not vis:
                self.refresh_osd()
            shown = vis
            time.sleep(0.2)

    def render_windows(self):
        """Returns list of (wnd, x, y, PIL RGBA image)."""
        wins = []
        if Image is None:
            return wins
        font = None
        for f in ("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                  "/usr/share/fonts/TTF/DejaVuSans.ttf"):
            if os.path.exists(f):
                font = ImageFont.truetype(f, 28)
                break
        font = font or ImageFont.load_default()
        if self.menu_open:
            w, h = 520, 60 + 50 * len(self.menu_items)
            img = Image.new("RGBA", (w, h), (20, 30, 60, 220))
            d = ImageDraw.Draw(img)
            d.rectangle([0, 0, w - 1, 48], fill=(200, 140, 0, 255))
            d.text((16, 8), "Mock VDR menu", fill=(0, 0, 0, 255), font=font)
            for i, it in enumerate(self.menu_items):
                y = 60 + 50 * i
                if i == self.menu_sel:
                    d.rectangle([8, y - 4, w - 9, y + 40], fill=(255, 255, 255, 255))
                    col = (0, 0, 0, 255)
                else:
                    col = (230, 230, 230, 255)
                d.text((24, y), it, fill=col, font=font)
            wins.append((1, 380, 120, img))
        if time.time() < self.info_until:
            ch = self.channels[self.cur]
            w, h = 1112, 121
            img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
            d = ImageDraw.Draw(img)
            d.rounded_rectangle([0, 0, w - 1, h - 1], 20, fill=(10, 10, 10, 200))
            d.text((30, 20), "%d  %s" % (ch.number, ch.name), fill=(252, 192, 36, 255), font=font)
            apids = ch.audio_pids
            if apids:
                pid = apids[self.audio_idx % len(apids)]
                d.text((30, 70), "audio pid 0x%x%s" % (pid, "  (paused)" if self.paused else ""),
                       fill=(220, 220, 220, 255), font=font)
            wins.append((2, 84, 560, img))
        return wins

    def refresh_osd(self, only=None, picture=True):
        wins = self.render_windows()
        with self.lock:
            targets = [only] if only else [c for c in self.clients.values() if c.config_ok]
        for c in targets:
            msgs = [b"OSDCMD\r\n" + osd_header(OSD_Size, w=OSD_W, h=OSD_H)]
            for wnd in (1, 2):
                if wnd not in [w[0] for w in wins]:
                    msgs.append(b"OSDCMD\r\n" + osd_header(OSD_Close, wnd=wnd))
                elif not picture:
                    msgs.append(b"OSDCMD\r\n" + osd_header(OSD_Close, wnd=wnd, flags=0x02))
            for wnd, x, y, img in (wins if picture else []):
                px = [(a << 24) | (r << 16) | (g << 8) | b for (r, g, b, a) in img.getdata()]
                data, num = encode_argb_rle(px, img.width, img.height)
                msgs.append(b"OSDCMD\r\n" + osd_header(
                    OSD_Set_ARGBRLE, wnd=wnd, x=x, y=y, w=img.width, h=img.height,
                    datalen=len(data), num_rle=num, has_data=True, flags=0x10) + data)
            msgs.append(b"OSDCMD\r\n" + osd_header(OSD_Commit))
            c.send_raw(b"".join(msgs))
        self.event("osd", windows=[w[0] for w in wins] if picture else [])


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("media", nargs="+", help="MPEG-TS files, one per channel")
    ap.add_argument("--port", type=int, default=37890)
    ap.add_argument("--bind", default="127.0.0.1")
    ap.add_argument("--port-file", help="write the listening port here")
    ap.add_argument("--log", help="append JSON event lines to this file")
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--rtt-ms", type=int, default=0,
                    help="handle control lines this late (a slow link)")
    ap.add_argument("--last-mark", type=float,
                    help="replay with a last cut mark this many seconds into the first "
                         "channel, VDR 2.8 with 'Pause at last mark'")
    ap.add_argument("--data-lag-ms", type=int, default=0,
                    help="deliver stream data this late after control lines: the plugin "
                         "writes data from its own queue (30-40 ms behind on a LAN)")
    ap.add_argument("--progress-poll-ms", type=int, default=0,
                    help="ask for the position this often, like VDR's progress display")
    ap.add_argument("--replay", action="store_true",
                    help="replay mode (LIVE 0) instead of live TV")
    ap.add_argument("--read-ahead", type=float, default=0.0,
                    help="seconds of stream sent at once after a jump, as VDR does in "
                         "replay (it hands frames out as fast as the client takes them)")
    ap.add_argument("--drop-after", type=float, default=0.0,
                    help="close every client connection once after S seconds")
    ap.add_argument("--ext", action="store_true",
                    help="offer the mpvfe plugin's CLOCK extension and answer position "
                         "requests from the client's reports instead of GETSTC")
    ap.add_argument("--dolby", action="store_true",
                    help="select a channel's AC-3/E-AC-3 track on a channel switch, as VDR "
                         "does with 'Use Dolby Digital'")
    ap.add_argument("--skip", type=float, default=15.0,
                    help="skip distance of keys 1/3 and Green/Yellow in seconds")
    args = ap.parse_args()
    MockVdr(args).serve()


if __name__ == "__main__":
    main()
