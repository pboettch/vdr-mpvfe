#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Live TV for the test bench: the iptv plugin's EXT protocol runs this when
# VDR tunes a channel ("U=livetv.sh|A=<n>" in channels.conf, set up by
# start_vdr.sh) and kills it when VDR leaves the channel. It sends one of
# the generated recordings, looped in real time, as a TS to the plugin's
# UDP port.
#
#   livetv.sh CHANNEL PORT      CHANNEL 1: SD (MPEG-2), 2: HD (H.264)
case "$1" in
  1) name=SD ;;
  2) name=HD ;;
  *) echo "livetv.sh: unknown channel $1" >&2; exit 1 ;;
esac
# One sender per port: VDR 2.6 with the iptv plugin sometimes starts the
# script twice for one tuning, and a sender can outlive the switch to the
# next channel; two streams on one port play at half speed, interleaved.
# The same channel again keeps its stream (a restart would jump in time),
# the other channel's sender always goes: one that survived its switch
# sent the old channel's video under the new channel's PMT (soak, 13 of 78
# streams in 60 fast switches).
for other in SD HD; do
  [ "$other" = "$name" ] || pkill -f "ffmpeg .*/$other/.*udp://127.0.0.1:$2[?]" 2>/dev/null
done
if pgrep -f "ffmpeg .*/$name/.*udp://127.0.0.1:$2[?]" >/dev/null; then
  exit 0
fi
set -- "$VDRFE_VIDEO/$name"/*.rec/00001.ts "$2"
exec ffmpeg -hide_banner -loglevel error -nostdin -re -stream_loop -1 -i "$1" \
  -map 0 -c copy -f mpegts -mpegts_flags +pat_pmt_at_frames \
  "udp://127.0.0.1:$2?pkt_size=1316"
