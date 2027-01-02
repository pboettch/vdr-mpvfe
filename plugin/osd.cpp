// SPDX-License-Identifier: GPL-2.0-or-later
#include "osd.h"

#include "device.h"
#include "server.h"

#include "osd_command.h"   // the client's OSD wire format (src/core)
#include "quantize.h"
#include "rle.h"

#include <algorithm>
#include <cstring>
#include <list>

namespace mpvfe {

namespace {

constexpr int kMaxWindows = 64;

cMutex osd_mutex;                    // all OSDs and the window handles
std::list<cMpvfeOsd *> open_osds;    // creation order
uint64_t used_windows = 0;

std::vector<uint8_t> Serialize(const vdrfe::OsdCommandHeader &h, const uint8_t *palette,
                               size_t palette_len, const uint8_t *data, size_t data_len)
{
  static const char kLine[] = "OSDCMD\r\n";
  std::vector<uint8_t> out(8 + 62 + palette_len + data_len);
  memcpy(out.data(), kLine, 8);
  vdrfe::write_osd_header(h, out.data() + 8);
  if (palette_len)
    memcpy(out.data() + 70, palette, palette_len);
  if (data_len)
    memcpy(out.data() + 70 + palette_len, data, data_len);
  return out;
}

} // namespace

// ---------------------------------------------------------------- provider

cMpvfeOsdProvider::cMpvfeOsdProvider(cMpvfeDevice &device) : device_(device) {}

cMpvfeOsdProvider::~cMpvfeOsdProvider()
{
  cMutexLock lock(&osd_mutex);
  for (cMpvfeOsd *o : open_osds)
    o->Detach();
}

bool cMpvfeOsdProvider::TrueColor(cMpvfeDevice &device)
{
  // Clients announce ARGB RLE ("INFO ARGBOSD RLE"); vdr-mpvfe does, and
  // vdr-sxfe with a video driver that has ARGB overlays. Without clients
  // VDR's skins still choose now, so say yes.
  return device.Server().AllArgbRle() || !device.Server().HasClients();
}

bool cMpvfeOsdProvider::ProvidesTrueColor()
{
  return TrueColor(device_);
}

cOsd *cMpvfeOsdProvider::CreateOsd(int Left, int Top, uint Level)
{
  return new cMpvfeOsd(device_, Left, Top, Level);
}

void cMpvfeOsdProvider::RefreshAll()
{
  cMutexLock lock(&osd_mutex);
  for (cMpvfeOsd *o : open_osds)
    o->Refresh();
}

// ---------------------------------------------------------------- OSD

cMpvfeOsd::cMpvfeOsd(cMpvfeDevice &device, int Left, int Top, uint Level)
    : cOsd(Left, Top, Level), device_(&device), level_(Level)
{
  cMutexLock lock(&osd_mutex);
  open_osds.push_back(this);
}

cMpvfeOsd::~cMpvfeOsd()
{
  cMutexLock lock(&osd_mutex);
  CloseWindows();
  FreeWindows();
  open_osds.remove(this);
}

// An inactive OSD (another one opened above it) is not shown.
void cMpvfeOsd::SetActive(bool On)
{
  cMutexLock lock(&osd_mutex);
  if (On == Active())
    return;
  cOsd::SetActive(On);
  if (On) {
    Refresh();
    Flush();  // what was drawn meanwhile
  } else {
    CloseWindows();
  }
}

bool cMpvfeOsd::AllocWindows(int n)
{
  FreeWindows();
  for (int i = 0; i < kMaxWindows && int(windows_.size()) < n; i++)
    if (!(used_windows & (uint64_t(1) << i))) {
      used_windows |= uint64_t(1) << i;
      windows_.push_back(i);
    }
  if (int(windows_.size()) < n) {
    FreeWindows();
    return false;
  }
  return true;
}

void cMpvfeOsd::FreeWindows()
{
  for (int w : windows_)
    used_windows &= ~(uint64_t(1) << w);
  windows_.clear();
}

eOsdError cMpvfeOsd::CanHandleAreas(const tArea *Areas, int NumAreas)
{
  eOsdError r = cOsd::CanHandleAreas(Areas, NumAreas);
  if (r != oeOk)
    return r;
  if (NumAreas > kMaxWindows)
    return oeTooManyAreas;
  // Skins (LCARS) ask for 32 bpp first and fall back to a palette: a
  // client without ARGB overlays (vdr-sxfe on some video drivers) would
  // show nothing of a true color OSD.
  if (NumAreas == 1 && Areas[0].bpp == 32)
    return device_ && cMpvfeOsdProvider::TrueColor(*device_) ? oeOk : oeBppNotSupported;
  for (int i = 0; i < NumAreas; i++)
    if (Areas[i].bpp < 1 || Areas[i].bpp > 8)
      return oeBppNotSupported;
  return oeOk;
}

eOsdError cMpvfeOsd::SetAreas(const tArea *Areas, int NumAreas)
{
  cMutexLock lock(&osd_mutex);
  CloseWindows();
  FreeWindows();
  images_.clear();
  eOsdError r = cOsd::SetAreas(Areas, NumAreas);
  if (r != oeOk)
    return r;
  if (!AllocWindows(std::max(1, NumAreas)))
    return oeTooManyAreas;
  double aspect;
  if (device_)
    device_->GetOsdSize(ref_w_, ref_h_, aspect);
  canvas_.clear();
  images_.resize(windows_.size());
  dirty_x1_ = dirty_y1_ = 1 << 30;
  dirty_x2_ = dirty_y2_ = -1;
  SendSize();
  return r;
}

void cMpvfeOsd::Send(const std::vector<uint8_t> &cmd)
{
  if (device_)
    device_->Server().Osd(cmd, cmd, cmd);
}

void cMpvfeOsd::Send(const std::vector<uint8_t> &argb, const std::vector<uint8_t> &raw,
                     const std::vector<uint8_t> &palette)
{
  if (device_)
    device_->Server().Osd(argb, raw, palette);
}

void cMpvfeOsd::SendSize()
{
  for (int w : windows_) {
    vdrfe::OsdCommandHeader h;
    h.cmd = vdrfe::OsdCmdId::Size;
    h.wnd = uint8_t(w);
    h.w = uint16_t(ref_w_);
    h.h = uint16_t(ref_h_);
    Send(Serialize(h, nullptr, 0, nullptr, 0));
  }
}

void cMpvfeOsd::CloseWindows()
{
  for (int w : windows_) {
    vdrfe::OsdCommandHeader h;
    h.cmd = vdrfe::OsdCmdId::Close;
    h.wnd = uint8_t(w);
    if (refresh_)
      h.flags |= vdrfe::OSDFLAG_REFRESH;
    Send(Serialize(h, nullptr, 0, nullptr, 0));
  }
  if (!refresh_ && !windows_.empty()) {
    vdrfe::OsdCommandHeader h;
    h.cmd = vdrfe::OsdCmdId::Flush;
    Send(Serialize(h, nullptr, 0, nullptr, 0));
  }
}

void cMpvfeOsd::SendArgb(int x, int y, int w, int h, const uint32_t *px, int stride)
{
  if (ref_w_ > 0 && ref_h_ > 0) {
    // the header has unsigned 16 bit positions: only what is on the OSD
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(ref_w_, x + w), y1 = std::min(ref_h_, y + h);
    px += size_t(y0 - y) * stride + (x0 - x);
    x = x0;
    y = y0;
    w = x1 - x0;
    h = y1 - y0;
  }
  if (w <= 0 || h <= 0 || windows_.empty())
    return;
  std::vector<uint32_t> rect(size_t(w) * h);
  for (int r = 0; r < h; r++)
    memcpy(&rect[size_t(r) * w], px + size_t(r) * stride, size_t(w) * 4);

  vdrfe::OsdCommandHeader hd;
  hd.wnd = uint8_t(windows_[0]);
  hd.layer = uint8_t(std::min<uint>(level_, 0xff));
  hd.x = uint16_t(x);
  hd.y = uint16_t(y);
  hd.w = uint16_t(w);
  hd.h = uint16_t(h);
  hd.dirty.x2 = uint16_t(w - 1);
  hd.dirty.y2 = uint16_t(h - 1);
  if (refresh_)
    hd.flags |= vdrfe::OSDFLAG_REFRESH;

  uint32_t num_rle = 0;
  std::vector<uint8_t> rle = vdrfe::encode_argb_rle(rect.data(), w, h, num_rle);
  vdrfe::OsdCommandHeader hr = hd;
  hr.cmd = vdrfe::OsdCmdId::SetArgbRle;
  hr.datalen = uint32_t(rle.size());
  hr.num_rle = num_rle;
  hr.has_data = true;
  // Clients with ARGB but without RLE get the raw pixels (server byte
  // order), clients without ARGB overlays a palette of 256 colors.
  vdrfe::OsdCommandHeader hw = hd;
  hw.cmd = vdrfe::OsdCmdId::SetArgb;
  hw.datalen = uint32_t(rect.size() * 4);
  hw.has_data = true;
  std::vector<uint8_t> palette;
  if (device_->Server().AnyWithoutArgb()) {
    std::vector<uint8_t> idx;
    std::vector<uint32_t> pal = vdrfe::quantize_argb(rect.data(), rect.size(), idx);
    palette = Lut8Command(windows_[0], x, y, w, h, idx.data(), int(pal.size()), pal.data());
  }
  Send(Serialize(hr, nullptr, 0, rle.data(), rle.size()),
       Serialize(hw, nullptr, 0, (const uint8_t *)rect.data(), rect.size() * 4), palette);
}

void cMpvfeOsd::SendImage(int wnd, const PaletteImage &image)
{
  Send(Lut8Command(wnd, image.x, image.y, image.w, image.h, image.idx.data(),
                   int(image.palette.size()), (const uint32_t *)image.palette.data()));
}

std::vector<uint8_t> cMpvfeOsd::Lut8Command(int wnd, int x, int y, int w, int h,
                                            const uint8_t *idx, int colors,
                                            const uint32_t *palette)
{
  std::vector<uint8_t> clut(size_t(colors) * 4);
  for (int i = 0; i < colors; i++) {
    tColor c = palette[i];
    clut[i * 4 + 0] = uint8_t(c >> 8);    // g
    clut[i * 4 + 1] = uint8_t(c);         // b
    clut[i * 4 + 2] = uint8_t(c >> 16);   // r
    clut[i * 4 + 3] = uint8_t(c >> 24);   // alpha
  }
  uint32_t num_rle = 0;
  std::vector<uint8_t> rle = vdrfe::encode_hdmv(idx, w, h, num_rle);
  vdrfe::OsdCommandHeader hd;
  hd.cmd = vdrfe::OsdCmdId::SetHdmv;
  hd.wnd = uint8_t(wnd);
  hd.layer = uint8_t(std::min<uint>(level_, 0xff));
  hd.x = uint16_t(x);
  hd.y = uint16_t(y);
  hd.w = uint16_t(w);
  hd.h = uint16_t(h);
  hd.dirty.x2 = uint16_t(w - 1);
  hd.dirty.y2 = uint16_t(h - 1);
  hd.datalen = uint32_t(rle.size());
  hd.num_rle = num_rle;
  hd.has_data = true;
  hd.colors = uint32_t(colors);
  hd.has_palette = colors > 0;
  if (refresh_)
    hd.flags |= vdrfe::OSDFLAG_REFRESH;
  return Serialize(hd, clut.data(), clut.size(), rle.data(), rle.size());
}

void cMpvfeOsd::Flush()
{
  cMutexLock lock(&osd_mutex);
  if (!Active() || !device_)
    return;
  if (IsTrueColor()) {
    LOCK_PIXMAPS;
    while (cPixmapMemory *pm = dynamic_cast<cPixmapMemory *>(RenderPixmaps())) {
      int x = Left() + pm->ViewPort().X(), y = Top() + pm->ViewPort().Y();
      int w = pm->ViewPort().Width(), h = pm->ViewPort().Height();
      const uint32_t *px = (const uint32_t *)pm->Data();
      SendArgb(x, y, w, h, px, w);
      // Keep the picture for clients that connect later.
      if (ref_w_ > 0 && ref_h_ > 0) {
        if (canvas_.empty())
          canvas_.assign(size_t(ref_w_) * ref_h_, 0);
        int x0 = std::max(0, x), y0 = std::max(0, y);
        int x1 = std::min(ref_w_, x + w), y1 = std::min(ref_h_, y + h);
        for (int r = y0; r < y1; r++)
          memcpy(&canvas_[size_t(r) * ref_w_ + x0], px + size_t(r - y) * w + (x0 - x),
                 size_t(std::max(0, x1 - x0)) * 4);
        if (x1 > x0 && y1 > y0) {
          dirty_x1_ = std::min(dirty_x1_, x0);
          dirty_y1_ = std::min(dirty_y1_, y0);
          dirty_x2_ = std::max(dirty_x2_, x1 - 1);
          dirty_y2_ = std::max(dirty_y2_, y1 - 1);
        }
      }
      DestroyPixmap(pm);
    }
    return;
  }
  cBitmap *bitmap;
  for (int i = 0; (bitmap = GetBitmap(i)) != nullptr; i++) {
    int x1 = 0, y1 = 0, x2 = bitmap->Width() - 1, y2 = bitmap->Height() - 1;
    if (bitmap->Dirty(x1, y1, x2, y2) && i < int(windows_.size())) {
      int colors = 0;
      const tColor *pal = bitmap->Colors(colors);
      if (pal) {
        // Keep the picture for clients that connect later.
        PaletteImage &image = images_[i];
        image.x = Left() + bitmap->X0();
        image.y = Top() + bitmap->Y0();
        image.w = bitmap->Width();
        image.h = bitmap->Height();
        const uint8_t *idx = (const uint8_t *)bitmap->Data(0, 0);
        image.idx.assign(idx, idx + size_t(image.w) * image.h);
        image.palette.assign(pal, pal + colors);
        SendImage(windows_[i], image);
      }
    }
    bitmap->Clean();
  }
}

void cMpvfeOsd::Refresh()
{
  // Called with osd_mutex held, mostly in the server's thread: no access to
  // VDR's pixmaps or bitmaps here (osd.h).
  if (!device_ || windows_.empty())
    return;
  refresh_ = true;
  CloseWindows();
  SendSize();
  if (IsTrueColor()) {
    if (!canvas_.empty() && dirty_x2_ >= dirty_x1_)
      SendArgb(dirty_x1_, dirty_y1_, dirty_x2_ - dirty_x1_ + 1, dirty_y2_ - dirty_y1_ + 1,
               &canvas_[size_t(dirty_y1_) * ref_w_ + dirty_x1_], ref_w_);
  } else {
    for (size_t i = 0; i < images_.size(); i++)
      if (!images_[i].idx.empty())
        SendImage(windows_[i], images_[i]);
  }
  refresh_ = false;
}

} // namespace mpvfe
