# Changelog

Releases are tagged `vX.Y.Z`; the version is in the file `VERSION`, shared
by the client and the mpvfe server plugin.

## 0.1.0 (not released yet)

First release.

Client (`vdr-mpvfe`), for a stock xineliboutput server (VDR 2.6, 2.8):

* live TV and replay: MPEG-2, H.264, HEVC video; AC-3, E-AC-3, AAC, MP2
  audio; recordings from VDR before 1.7 (PES)
* VDR's OSD, palette and true color, scaled and blended over the video
* keys as vdr-sxfe (`XKeySym`, existing `remote.conf` entries) or VDR key
  names; vdr-sxfe's window options (`-g`, `-w`, `-h`, `-f`)
* pause, fast forward and rewind with pictures, jumps, still pictures,
  cutting marks; replay resumes at the picture shown
* VDR 2.8 "Pause at last mark": Play at the last mark pauses there with its
  picture shown, also over slow links
* position requests answered ahead of time while VDR polls (slow links)
* Dolby/DTS passthrough to a receiver (`--passthrough`); a new stream
  starts on VDR's audio track, not on the previous stream's track number
  (mpv switched tracks after recording -> live TV or a channel change),
  and a stream replaced before it had data no longer ends as a failed file
  (mpv closed the audio output; with passthrough on PipeWire the new one
  could stand)
* live TV stays on hardware decoding after a channel change; mpv changed to
  software decoding when the stream started between two keyframes
* OSD sizes from the server are limited (4096x4096 pixels): a broken server
  could make the client run out of memory
* a client connecting while a palette OSD is drawn no longer gets a half
  drawn picture (plugin)
* a client that froze while replay is paused no longer delays VDR by a second
  or two at every picture (plugin)
* a server that vanishes (power cut, cable pulled) is noticed after about
  20 s and the client reconnects; it showed its last picture for up to 2 h
* reconnect, LAN discovery; Linux, Windows and macOS builds
* macOS: the video window opens (Cocoa event loop on the main thread;
  after a patch by stegro)

mpvfe server plugin (experimental, replaces xineliboutput's server side):

* same protocol and port: vdr-sxfe and vdr-mpvfe connect unchanged
* `CLOCK`: VDR's position from the picture the client shows; `PACE`:
  read-ahead limited to 3 s of playing time (progress display within
  0.1 s, no 1024-frame limit)
* several clients; `--clock-client` picks the one whose position counts
* a client that takes none of its data for 10 s is closed: a frozen client
  stopped replay for all of them
* a clock client whose picture does not move (it takes its data but shows
  none) no longer holds replay: after 5 s the plugin takes the clock from
  another client
* no stop at the cuts of a replay with "Skip edited parts", or at a
  reception gap: PACE counts playing time, not the jump of the timestamps
* a data connection reset while it is set up no longer leaves its closed
  descriptor in use (the plugin's thread ran on a full core and could
  close a file VDR had opened)
* connections that say nothing are closed after 10 s (16 at most), a
  client without a data connection after 30 s: they could use up VDR's
  open files
* clients can use 16 remote names for their keys: VDR kept every new one
  until it ended
* a client connecting while a menu is open gets all of it
* smooth fast forward/rewind with interlaced HD coded as fields (PAFF)
* a client joining a paused replay plays on after Play
* Play after fast forward/rewind no longer stands 1-4 s now and then
  (the client reported the old stream's position for the new one)

Debian package of the plugin (`debian/`, `vdr-plugin-mpvfe`), installed
disabled next to xineliboutput. It builds in isolated environments (sbuild,
debspawn): pkg-config is a build dependency, the Makefile stops when VDR's
pkg-config data is missing instead of installing `/libvdr-mpvfe.so.`, and
the plugin is compiled with `-fPIC` (reported on vdr-portal.de).
