#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Generate test transport streams similar to DVB broadcasts:
#   hd.ts  1280x720 H.264 + E-AC-3 + MP2 (two audio tracks), 50 fps,
#          open GOP: non-IDR keyframes with recovery points, B-frames
#          (like broadcasts; matters for trick play)
#   sd.ts  720x576 interlaced MPEG-2 + MP2, 25 fps
#   hd2.ts hd.ts with the tracks in another order: MP2 first, E-AC-3 second
# Constant mux rate so the mock server can pace them in real time.
set -e
out=${1:-"$(dirname "$0")/media"}
dur=${2:-20}
mkdir -p "$out"

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i "testsrc2=size=1280x720:rate=50,drawtext=text='HD %{pts\:hms}':fontsize=48:x=40:y=40:fontcolor=white:box=1:boxcolor=black@0.5" \
  -f lavfi -i "sine=frequency=440:sample_rate=48000" \
  -f lavfi -i "sine=frequency=880:sample_rate=48000" \
  -t "$dur" -map 0:v -map 1:a -map 2:a \
  -c:v libx264 -preset veryfast -x264-params keyint=50:min-keyint=50:scenecut=0:open-gop=1:bframes=2 -b:v 3M -maxrate 3M -bufsize 1M \
  -c:a:0 eac3 -b:a:0 192k -c:a:1 mp2 -b:a:1 128k \
  -metadata:s:a:0 language=fra -metadata:s:a:1 language=deu \
  -f mpegts -muxrate 4M -mpegts_service_id 1 -mpegts_pmt_start_pid 0x84 \
  "$out/hd.ts" 2>/dev/null || \
ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i "testsrc2=size=1280x720:rate=50" \
  -f lavfi -i "sine=frequency=440:sample_rate=48000" \
  -f lavfi -i "sine=frequency=880:sample_rate=48000" \
  -t "$dur" -map 0:v -map 1:a -map 2:a \
  -c:v libx264 -preset veryfast -x264-params keyint=50:min-keyint=50:scenecut=0:open-gop=1:bframes=2 -b:v 3M -maxrate 3M -bufsize 1M \
  -c:a:0 eac3 -b:a:0 192k -c:a:1 mp2 -b:a:1 128k \
  -metadata:s:a:0 language=fra -metadata:s:a:1 language=deu \
  -f mpegts -muxrate 4M -mpegts_service_id 1 -mpegts_pmt_start_pid 0x84 \
  "$out/hd.ts"

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i "smptebars=size=720x576:rate=25,setfield=tff" \
  -f lavfi -i "sine=frequency=660:sample_rate=48000" \
  -t "$dur" \
  -c:v mpeg2video -flags +ilme+ildct -g 12 -b:v 4M -maxrate 4M -bufsize 1835k \
  -c:a mp2 -b:a 192k \
  -f mpegts -muxrate 5M -mpegts_service_id 2 \
  "$out/sd.ts"

ffmpeg -hide_banner -loglevel error -y -i "$out/hd.ts" \
  -map 0:v -map 0:a:1 -map 0:a:0 -c copy \
  -f mpegts -muxrate 4M -mpegts_service_id 3 -mpegts_pmt_start_pid 0x84 \
  "$out/hd2.ts"

ls -l "$out"
