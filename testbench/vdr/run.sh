#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run the real-VDR tests in a container (podman or docker):
#   testbench/vdr/run.sh 2.8 [check ...]     VDR 2.8 (apt.vdr-portal.de)
#   testbench/vdr/run.sh 2.6 [check ...]     VDR 2.6.9 (Debian 13)
# Builds the image (cached), builds the client in build-vdrXX/ and the mpvfe
# plugin (plugin/) inside the container and runs testbench/run_vdr_tests.py.
# VDRFE_PLUGIN=mpvfe tests against the mpvfe plugin instead of
# xineliboutput. VDRFE_STRICT=1 makes known server-side failures fail the
# run; CONTAINER_ENGINE=docker picks the engine.
set -e
ver=${1:?VDR version: 2.6 or 2.8}
shift
repo=$(cd "$(dirname "$0")/../.." && pwd)
tag=vdrfe-vdr$(echo "$ver" | tr -d .)
engine=${CONTAINER_ENGINE:-$(command -v podman || command -v docker)}
[ -n "$engine" ] || { echo "needs podman or docker" >&2; exit 1; }

"$engine" build -q -f "$repo/testbench/vdr/Containerfile" --build-arg VDR="$ver" \
  -t "$tag" "$repo/testbench/vdr" >/dev/null
"$engine" run --rm -v "$repo:/repo:Z" -w /repo -e VDRFE_STRICT -e VDRFE_PLUGIN -e VDRFE_PLUGIN_ARGS -e VDRFE_SOAK_MIN "$tag" sh -c '
  set -e
  b=build-'"$tag"'
  cmake -S . -B $b -G Ninja >/dev/null
  cmake --build $b >/dev/null
  make -s -C plugin BUILDDIR=../$b/plugin SOFILE=../$b/plugin/libvdr-mpvfe.so install >/dev/null
  # a failed run keeps the client logs in $b/logs (CI uploads them)
  python3 -I testbench/run_vdr_tests.py $b/vdr-mpvfe /tmp/vdrtest "$@" || {
    rc=$?
    rm -rf "${b:?}/logs" && mkdir -p "$b/logs" && cp /tmp/vdrtest/*.log "$b/logs/"
    exit $rc
  }
' sh "$@"
