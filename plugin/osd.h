// SPDX-License-Identifier: GPL-2.0-or-later
//
// VDR's OSD for the remote clients: true-color OSDs go out as ARGB RLE,
// palette OSDs as HDMV RLE (docs/protocol.md, "OSD commands"), the same
// commands xineliboutput sends. Unlike xineliboutput, an OSD keeps the
// picture it sent: a client that connects while a menu is open gets all of
// it, not only the next update. Refresh() sends only that copy. It runs in
// the server's thread, and VDR's pixmaps and bitmaps belong to the thread
// that draws: they can hold half a picture, and have no lock of their own.
#pragma once

#include <vdr/osd.h>

#include <cstdint>
#include <vector>

namespace mpvfe {

class cMpvfeDevice;

class cMpvfeOsdProvider : public cOsdProvider {
public:
  explicit cMpvfeOsdProvider(cMpvfeDevice &device);
  ~cMpvfeOsdProvider() override;
  // Re-sends every open OSD (a client finished connecting).
  static void RefreshAll();

protected:
  cOsd *CreateOsd(int Left, int Top, uint Level) override;
  bool ProvidesTrueColor() override;

public:
  // Every ready client announced ARGB RLE, or none is connected (VDR's skins
  // still choose then).
  static bool TrueColor(cMpvfeDevice &device);

private:
  cMpvfeDevice &device_;
};

class cMpvfeOsd : public cOsd {
public:
  cMpvfeOsd(cMpvfeDevice &device, int Left, int Top, uint Level);
  ~cMpvfeOsd() override;

  eOsdError CanHandleAreas(const tArea *Areas, int NumAreas) override;
  eOsdError SetAreas(const tArea *Areas, int NumAreas) override;
  void SetActive(bool On) override;
  void Flush() override;
  void Refresh();
  void Detach() { device_ = nullptr; }

private:
  cMpvfeDevice *device_;
  uint level_;
  std::vector<int> windows_;      // window handles, one per area
  int ref_w_ = 0, ref_h_ = 0;     // OSD reference size
  bool refresh_ = false;

  // True color: what the clients show, for Refresh().
  std::vector<uint32_t> canvas_;
  int dirty_x1_ = 1 << 30, dirty_y1_ = 1 << 30, dirty_x2_ = -1, dirty_y2_ = -1;
  // Palette: the same, one picture per area (empty: nothing sent yet).
  struct PaletteImage {
    int x = 0, y = 0, w = 0, h = 0;
    std::vector<uint8_t> idx;
    std::vector<tColor> palette;
  };
  std::vector<PaletteImage> images_;

  bool AllocWindows(int n);
  void FreeWindows();
  void SendSize();
  void CloseWindows();
  void SendArgb(int x, int y, int w, int h, const uint32_t *px, int stride);
  void SendImage(int wnd, const PaletteImage &image);
  // The same command to every client, or per client kind (Server::Osd).
  void Send(const std::vector<uint8_t> &cmd);
  void Send(const std::vector<uint8_t> &argb, const std::vector<uint8_t> &raw,
            const std::vector<uint8_t> &palette);
  std::vector<uint8_t> Lut8Command(int wnd, int x, int y, int w, int h, const uint8_t *idx,
                                   int colors, const uint32_t *argb_palette);
};

} // namespace mpvfe
