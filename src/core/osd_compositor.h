// SPDX-License-Identifier: GPL-2.0-or-later
//
// Keeps the state of all OSD windows sent by the server and composes them
// into a single ARGB canvas of the OSD reference size (OSD_Size, e.g.
// 1280x720 or 1920x1080).
#pragma once

#include "osd_command.h"
#include "rle.h"

#include <map>
#include <string>

namespace vdrfe {

class OsdCompositor {
public:
  struct Window {
    int x = 0, y = 0;
    uint8_t layer = 0;
    uint8_t flags = 0;
    ArgbImage img;
    // ARGB windows are a canvas of the OSD size; every ARGB command paints
    // its rectangle into it (partial updates), as xineliboutput's own
    // client does. Palette commands replace the window.
    bool canvas = false;
    bool canvas_reset = false;  // OSD_Size seen: next ARGB update starts clean
    int px1 = 0, py1 = 0, px2 = 0, py2 = 0;  // canvas: union of painted areas
  };

  // Apply one command. Returns true if the visible OSD changed.
  // On decode errors the window is left unchanged and `error` is set.
  bool apply(const OsdCommand &cmd, std::string *error = nullptr);

  // Remove all windows (e.g. on reconnect).
  void clear();

  int width() const { return width_; }
  int height() const { return height_; }
  bool empty() const { return windows_.empty(); }
  const std::map<int, Window> &windows() const { return windows_; }

  // Bounding box of all visible windows, clipped to the canvas.
  // Returns false if nothing is visible.
  bool bounds(int &x, int &y, int &w, int &h) const;

  // Compose the full canvas (width() x height()), straight alpha.
  ArgbImage compose() const;

  // Optional video window (OSD_VideoWindow); w == 0 means full screen.
  struct VideoWindow {
    int x = 0, y = 0, w = 0, h = 0;
  };
  VideoWindow video_window() const { return video_window_; }

private:
  bool paint_argb(const OsdCommand &cmd, std::string *error);

  int width_  = 720;
  int height_ = 576;
  std::map<int, Window> windows_;
  VideoWindow video_window_;
};

// Scale a straight-alpha ARGB image to dw x dh and convert it to
// premultiplied BGRA bytes (as expected by mpv's overlay-add, "bgra").
// Uses bilinear filtering for downscaling-friendly results on
// premultiplied values (no dark fringes around transparent edges).
void scale_to_premultiplied_bgra(const ArgbImage &src, int sx, int sy, int sw, int sh,
                                 int dw, int dh, uint8_t *dst, size_t dst_stride);

} // namespace vdrfe
