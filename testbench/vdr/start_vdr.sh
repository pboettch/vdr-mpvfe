#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Start a headless VDR in the test container: no DVB hardware, the output
# plugin as the only (primary) device on port 37890, SVDRP on 6419,
# recordings from VIDEODIR. Waits until SVDRP answers.
#
#   start_vdr.sh WORKDIR VIDEODIR [extra VDR options]
# Setup options (setup.conf) can be given as SETUP="Key = Value;Key = Value".
# VDRFE_PLUGIN=mpvfe uses this repository's plugin (installed by run.sh)
# instead of xineliboutput; VDRFE_PLUGIN_ARGS adds options (--pace=0).
set -e
work=${1:?work directory}
video=${2:?video directory}
shift 2
conf="$work/conf"
mkdir -p "$conf/plugins/xineliboutput" "$work/cache"
# channel 1: something to tune at start (nothing can be received); 2 and 3:
# live TV through the iptv plugin, the SD and HD recordings looped in real
# time by livetv.sh
cat > "$conf/channels.conf" <<EOF
Test;Test:12188:hC34M2S0:S19.2E:27500:5110=2:5120=deu@3:0:0:1:1:1:0
Live SD;IPTV:10:S=0|P=0|F=EXT|U=livetv.sh|A=1:I:0:256=2:257=deu@3:0:0:1:0:0:10
Live HD;IPTV:20:S=0|P=0|F=EXT|U=livetv.sh|A=2:I:0:256=27:257=deu@3:0:0:1:0:0:20
EOF
install -D -m755 "$(dirname "$0")/livetv.sh" /usr/share/vdr/plugins/iptv/livetv.sh
export VDRFE_VIDEO="$video"
printf '127.0.0.1\n0.0.0.0/0\n' > "$conf/svdrphosts.conf"
printf '127.0.0.1\n0.0.0.0/0\n' > "$conf/plugins/xineliboutput/allowed_hosts.conf"
: > "$conf/setup.conf"
echo "$SETUP" | tr ';' '\n' | sed '/^ *$/d' >> "$conf/setup.conf"
chown -R vdr:vdr "$work" "$video" 2>/dev/null || true

case "${VDRFE_PLUGIN:-xineliboutput}" in
  mpvfe) plugin="mpvfe --primary --remote=37890 --no-discovery ${VDRFE_PLUGIN_ARGS:-}" ;;
  xineliboutput) plugin="xineliboutput --local=none --primary --remote=37890" ;;
  *) echo "unknown VDRFE_PLUGIN $VDRFE_PLUGIN" >&2; exit 1 ;;
esac

setpriv --reuid=vdr --regid=vdr --init-groups \
  vdr -c "$conf" -E "$work/epg.data" --cachedir="$work/cache" \
  -L /usr/lib/vdr/plugins -v "$video" -r /usr/share/vdr \
  --no-kbd -l 3 --log=3 -p 6419 \
  -P "$plugin" -P "iptv --devices=1" \
  "$@" > "$work/vdr.log" 2>&1 &
echo $! > "$work/vdr.pid"

for i in $(seq 1 100); do
  if python3 -I -c "
import socket, sys
s = socket.create_connection(('127.0.0.1', 6419), 1)
sys.exit(0 if s.recv(200).startswith(b'220') else 1)" 2>/dev/null; then
    echo "VDR $(vdr --version 2>/dev/null | head -1 | cut -d' ' -f2) ready (pid $(cat "$work/vdr.pid"))"
    exit 0
  fi
  sleep 0.2
done
echo "VDR did not start:" >&2
cat "$work/vdr.log" >&2
exit 1
