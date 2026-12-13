// SPDX-License-Identifier: GPL-2.0-or-later
//
// Offline check of the trick play retiming: runs TsRetimer (and, for
// H.264, H264Renumber) over a transport stream file and writes the result.
// The input must be an I-frame-only trick play stream as the server sends it,
// with its original timestamps (a `vdr-mpvfe --stream-dump` file is already
// retimed); renumbering a normal stream with P/B-frames breaks it.
// Then see whether the decoder keeps every picture:
//
//   vdrfe_retime_file in.ts out.ts 0x1842 h264
//   ffprobe -v error -select_streams v -count_frames
//           -show_entries stream=nb_read_frames out.ts   (one line)
#include "ts_retime.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

int main(int argc, char **argv)
{
  if (argc < 4) {
    std::fprintf(stderr,
                 "usage: %s IN.ts OUT.ts VIDEO_PID [h264] [INTERVAL]\n"
                 "  INTERVAL: 90 kHz ticks per picture (default 3600 = 40 ms)\n",
                 argv[0]);
    return 2;
  }
  std::FILE *f = std::fopen(argv[1], "rb");
  if (!f) {
    std::perror(argv[1]);
    return 1;
  }
  std::vector<uint8_t> d;
  uint8_t buf[188 * 512];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
    d.insert(d.end(), buf, buf + n);
  std::fclose(f);

  bool h264        = argc > 4 && !std::strcmp(argv[4], "h264");
  int64_t interval = argc > 5 ? std::strtoll(argv[5], nullptr, 0) : 3600;
  vdrfe::TsRetimer r;
  r.start(int(std::strtol(argv[3], nullptr, 0)), interval, h264);
  // feed in chunks like the server's data frames
  const size_t chunk = 188 * 300;
  for (size_t off = 0; off < d.size(); off += chunk)
    r.process(d.data() + off, std::min(chunk, d.size() - off));
  std::printf("pictures %zu", r.pictures());
  if (h264)
    std::printf(", slices renumbered %zu, skipped %zu", r.renumber().rewritten(),
                r.renumber().skipped());
  std::printf("\n");

  f = std::fopen(argv[2], "wb");
  if (!f || std::fwrite(d.data(), 1, d.size(), f) != d.size()) {
    std::perror(argv[2]);
    return 1;
  }
  std::fclose(f);
  return 0;
}
