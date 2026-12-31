// SPDX-License-Identifier: GPL-2.0-or-later
#include "device.h"

#include "osd.h"
#include "server.h"

#include <vdr/remote.h>
#include <vdr/remux.h>

#include <algorithm>
#include <cstring>

namespace mpvfe {

namespace {

constexpr size_t kBatchBytes = 2048 - TS_SIZE - 1;   // as xineliboutput
constexpr int kSyncTimeoutMs = 1000;
constexpr int kFlushTimeoutMs = 1000;
constexpr int kStcTimeoutMs = 300;
constexpr int kStillRepeat = 3;

// PTS of an MPEG-2 PES packet header, -1 if it has none.
int64_t PesPts(const uchar *p, int n)
{
  if (n < 14 || p[0] || p[1] || p[2] != 1 || (p[6] & 0xc0) != 0x80 || !(p[7] & 0x80))
    return -1;
  const uchar *t = p + 9;
  return (int64_t(t[0] & 0x0e) << 29) | (int64_t(t[1]) << 22) | (int64_t(t[2] & 0xfe) << 14) |
         (int64_t(t[3]) << 7) | (t[4] >> 1);
}

void ZeroPesPts(uchar *p, int n)
{
  if (PesPts(p, n) < 0)
    return;
  uchar *t = p + 9;
  t[0] = (t[0] & 0xf1) | 0x01;
  t[1] = 0;
  t[2] = 0x01;
  t[3] = 0;
  t[4] = 0x01;
}

bool IsVideoPes(const uchar *p, int n)
{
  return n >= 4 && !p[0] && !p[1] && p[2] == 1 && (p[3] & 0xf0) == 0xe0;
}

} // namespace

cMpvfeDevice::cMpvfeDevice(cServer &server, int osd_width, int osd_height)
    : server_(server), osd_w_(osd_width), osd_h_(osd_height)
{
  server_.SetState("novideo", "NOVIDEO 0");
  server_.SetState("live", "LIVE 0");
  server_.SetState("trick", "TRICKSPEED 1");
}

cMpvfeDevice::~cMpvfeDevice() = default;

void cMpvfeDevice::MakePrimaryDevice(bool On)
{
  cDevice::MakePrimaryDevice(On);
  if (On)
    new cMpvfeOsdProvider(*this);
}

void cMpvfeDevice::GetOsdSize(int &Width, int &Height, double &PixelAspect)
{
  Width = osd_w_;
  Height = osd_h_;
  PixelAspect = 16.0 / 9.0 / Width * Height;
}

void cMpvfeDevice::SetVolumeDevice(int Volume)
{
  std::string line = "VOLUME " + std::to_string(Volume * 100 / 255);
  server_.SetState("volume", line);
  server_.Control(line);
}

// ---------------------------------------------------------------- batching

void cMpvfeDevice::Batch(const uchar *ts)
{
  cMutexLock lock(&batch_mutex_);
  batch_.insert(batch_.end(), ts, ts + TS_SIZE);
  if (batch_.size() >= kBatchBytes) {
    server_.Play(batch_.data(), batch_.size());
    batch_.clear();
  }
}

void cMpvfeDevice::FlushBatch()
{
  cMutexLock lock(&batch_mutex_);
  if (!batch_.empty()) {
    server_.Play(batch_.data(), batch_.size());
    batch_.clear();
  }
}

void cMpvfeDevice::DiscardBatch()
{
  cMutexLock lock(&batch_mutex_);
  batch_.clear();
}

// ---------------------------------------------------------------- state

void cMpvfeDevice::SetLive(bool on)
{
  if (live_ == on)
    return;
  live_ = on;
  std::string line = on ? "LIVE 1" : "LIVE 0";
  server_.SetState("live", line);
  server_.Control(line);
}

void cMpvfeDevice::SetNoVideo(bool on)
{
  if (novideo_ == int(on))
    return;
  novideo_ = on;
  std::string line = on ? "NOVIDEO 1" : "NOVIDEO 0";
  server_.SetState("novideo", line);
  server_.Control(line);
}

// xineliboutput's cXinelibDevice::TrickSpeed(), with VDR's speed values
// (device.h): fast forward/rewind 6 3 1, slow forward 8 4 2, slow rewind
// 63 48 24 (or 96 48 24); -1 is normal play, 0 pause.
void cMpvfeDevice::SetTrick(int Speed)
{
  if (trick_ == Speed)
    return;
  trick_ = Speed;
  std::string line;
  bool iframes = false;
  if (Speed == 8 || Speed == 4 || Speed == 2) {
    line = "TRICKSPEED " + std::to_string(Speed);        // slow: every frame, slower
  } else if (Speed >= 12) {
    line = "TRICKSPEED " + std::to_string((Speed + 11) / 12) + " Backwards";
    iframes = true;                                        // slow rewind: I-frames
  } else if (Speed == 6 || Speed == 3 || Speed == 1) {
    // Fast: I-frames only, in either direction. The plugin always says
    // "Backwards" here (VDR flushes before trick play), clients rely on it.
    line = "TRICKSPEED -" + std::to_string(12 / Speed) + " Backwards";
    iframes = true;
  } else if (Speed == 0) {
    line = "TRICKSPEED 0";
  } else {
    trick_ = -1;
    line = "TRICKSPEED 1";
  }
  no_audio_ = iframes;
  server_.ClockIFrames(iframes);
  server_.SetState("trick", line);
  server_.Control(line);
  server_.Rpc("SYNC", kSyncTimeoutMs);
}

void cMpvfeDevice::Discard()
{
  uint64_t pos = server_.StreamPos();
  if (pos == last_clear_pos_)
    return;  // nothing new since the last one
  last_clear_pos_ = pos;
  std::string line = "DISCARD " + std::to_string(pos) + " " + std::to_string(server_.Frames());
  // Both connections: the client applies it once, whichever comes first.
  server_.Control(line);
  server_.ControlInBand(line);
  server_.ClockFlush(pos);
}

bool cMpvfeDevice::SetPlayMode(ePlayMode PlayMode)
{
  cMutexLock lock(&mutex_);
  play_mode_ = PlayMode;
  SetTrick(-1);
  if (PlayMode == pmAudioOnlyBlack) {
    server_.ControlInBand("BLANK");
    SetNoVideo(true);
  } else {
    if (PlayMode != pmNone) {
      // A new player. Its PAT/PMT come after this call (VDR 2.6 and 2.8),
      // so the old ones can go; never drop them later in the stream
      // (docs/lessons.md: VDR 2.8 live TV without PAT/PMT).
      server_.ClearHeader();
      SetLive(Transferring());
      SetNoVideo(false);
    }
    DiscardBatch();
    Discard();
    server_.Control("STILL 0");
  }
  return true;
}

void cMpvfeDevice::Clear()
{
  {
    cMutexLock lock(&mutex_);
    DiscardBatch();
    SetTrick(-1);
    Discard();
    server_.Control("STILL 0");
  }
  cDevice::Clear();
}

void cMpvfeDevice::Play()
{
  {
    cMutexLock lock(&mutex_);
    FlushBatch();
    SetLive(false);
    server_.Control("STILL 0");
    SetTrick(-1);
  }
  cDevice::Play();
}

void cMpvfeDevice::Freeze()
{
  {
    cMutexLock lock(&mutex_);
    FlushBatch();
    SetTrick(0);
  }
  cDevice::Freeze();
}

void cMpvfeDevice::TrickSpeed(int Speed, bool Forward)
{
  cMutexLock lock(&mutex_);
  FlushBatch();
  SetTrick(Speed);
}

void cMpvfeDevice::StillPicture(const uchar *Data, int Length)
{
  if (!Data || Length <= 0)
    return;
  // Skip pictures that come in too fast (moving cutting marks).
  if (cRemote::HasKeys()) {
    uint64_t now = cTimeMs::Now();
    if (now - still_shown_ms_ < 500)
      return;
    still_shown_ms_ = now;
  }
  cMutexLock lock(&mutex_);
  bool ts = Data[0] == TS_SYNC_BYTE;
  DiscardBatch();
  Discard();
  SetNoVideo(false);
  SetLive(false);
  server_.Control("STILL 1");
  server_.ClockIFrames(true);  // the position is the picture itself
  server_.Rpc("SYNC", kSyncTimeoutMs);

  trick_ = -1;
  skip_audio_ = true;
  for (int i = 0; i < kStillRepeat; i++) {
    if (ts) {
      for (int done = 0; done + TS_SIZE <= Length;) {
        int n = PlayTs(Data + done, Length - done, true);
        if (n > 0)
          done += n;
        else
          cCondWait::SleepMs(5);
      }
    } else {
      PlayPes(Data, Length, true);
    }
  }
  FlushBatch();
  for (int t = 0; t < 60 && !server_.QueuesEmpty(); t += 5)
    cCondWait::SleepMs(5);
  server_.Rpc("FLUSH 50 " + std::to_string(server_.StreamPos()) + " " +
                  std::to_string(server_.Frames()),
              kFlushTimeoutMs);
  trick_ = 0;  // Play() then sends TRICKSPEED 1 and leaves still mode
  skip_audio_ = false;
}

// ---------------------------------------------------------------- data

int cMpvfeDevice::PlayTs(const uchar *Data, int Length, bool VideoOnly)
{
  if (!Data) {
    DiscardBatch();
    return cDevice::PlayTs(Data, Length, VideoOnly);
  }
  int played = 0;
  while (Length >= TS_SIZE) {
    // At the start of a frame: of the video, or of any audio PES when there
    // is no video (radio). Not for live TV (real time) and still pictures
    // (StillPicture() writes until all is taken, and must not wait).
    if (!live_ && !skip_audio_ && TsPayloadStart(Data) && FrameStartPid(TsPid(Data)) &&
        !ClientsReady(ContinuesPicture(Data))) {
      FlushBatch();
      return played;  // VDR polls, then hands over the rest again
    }
    int r = cDevice::PlayTs(Data, TS_SIZE, VideoOnly);
    if (r != TS_SIZE)
      return played ? played : r;
    int pid = TsPid(Data);
    if (TsHasPayload(Data) && TsPayloadOffset(Data) < TS_SIZE &&
        (pid == PATPID || PatPmtParser()->IsPmtPid(pid))) {
      // PAT/PMT: to the clients, and kept for clients that connect later.
      server_.SetHeader(Data, TS_SIZE, pid == PATPID);
      Batch(Data);
      FlushBatch();
      int patv, pmtv;
      if (pid != PATPID && PatPmtParser()->GetVersions(patv, pmtv) && play_mode_ != pmAudioOnlyBlack)
        SetNoVideo(!PatPmtParser()->Vpid() && PatPmtParser()->Apid(0));
    }
    played += TS_SIZE;
    Data += TS_SIZE;
    Length -= TS_SIZE;
  }
  return played;
}

bool cMpvfeDevice::FrameStartPid(int pid)
{
  int vpid = PatPmtParser()->Vpid();
  if (vpid)
    return pid == vpid;
  return pid != PATPID && !PatPmtParser()->IsPmtPid(pid);
}

int cMpvfeDevice::PlayTsVideo(const uchar *Data, int Length)
{
  if (!Data)
    return 1;  // VDR 2.8 Drain(): nothing held back here
  if (play_mode_ == pmAudioOnlyBlack)
    return Length;
  if (TsPayloadStart(Data)) {
    int off = TsPayloadOffset(Data);
    if (off < TS_SIZE) {
      int64_t pts = PesPts(Data + off, TS_SIZE - off);
      if (pts >= 0)
        server_.ClockFrameSent(pts);
    }
  }
  Batch(Data);
  return Length;
}

int cMpvfeDevice::PlayTsAudio(const uchar *Data, int Length)
{
  if (!Data)
    return 1;
  if (no_audio_ || skip_audio_)
    return Length;
  Batch(Data);
  return Length;
}

int cMpvfeDevice::PlayVideo(const uchar *Data, int Length)
{
  if (play_mode_ == pmAudioOnlyBlack || !IsVideoPes(Data, Length))
    return Length;
  FlushBatch();
  int64_t pes_pts = PesPts(Data, Length);
  if (!live_ && !skip_audio_ &&
      !ClientsReady(pes_pts >= 0 && server_.ClockContinuesPicture(pes_pts)))
    return 0;
  if (skip_audio_) {
    // Still picture of a PES recording: PTS 0, as xineliboutput.
    std::vector<uchar> copy(Data, Data + Length);
    ZeroPesPts(copy.data(), Length);
    server_.ClockFrameSent(0);
    server_.Play(copy.data(), copy.size());
    return Length;
  }
  if (pes_pts >= 0)
    server_.ClockFrameSent(pes_pts);
  server_.Play(Data, Length);
  return Length;
}

int cMpvfeDevice::PlayAudio(const uchar *Data, int Length, uchar Id)
{
  if (no_audio_ || skip_audio_)
    return Length;
  FlushBatch();
  if (!live_ && !ClientsReady())
    return 0;  // radio recordings in PES have no video to wait at
  server_.Play(Data, Length);
  return Length;
}

// ---------------------------------------------------------------- flow

bool cMpvfeDevice::Poll(cPoller &Poller, int TimeoutMs)
{
  FlushBatch();
  if (trick_ == 0) {
    cCondWait::SleepMs(std::min(TimeoutMs, 20));
    return Poller.Poll(0);
  }
  if (live_)
    return true;  // the broadcast sets the pace
  for (int waited = 0;; waited += 5) {
    if (ClientsReady())
      return true;
    if (waited >= TimeoutMs)
      return false;
    cCondWait::SleepMs(5);
  }
}

bool cMpvfeDevice::ClientsReady(bool same_picture)
{
  return server_.HasClients() && server_.MaxQueued() + 8128 <= server_.Config().queue_bytes &&
         (same_picture || server_.PaceAllows());
}

bool cMpvfeDevice::ContinuesPicture(const uchar *Data)
{
  int off = TsPayloadOffset(Data);
  if (off >= TS_SIZE)
    return false;
  int64_t pts = PesPts(Data + off, TS_SIZE - off);
  return pts >= 0 && server_.ClockContinuesPicture(pts);
}

int64_t cMpvfeDevice::GetSTC()
{
  FlushBatch();
  int64_t stc = server_.HasClock() ? server_.ClockStc() : server_.RequestStc(kStcTimeoutMs);
  if (stc >= 0)
    last_stc_ = stc;
  else
    stc = last_stc_;  // nothing known (yet): the last position, not -1
  return stc;
}

bool cMpvfeDevice::Drain(int timeout_ms)
{
  {
    cMutexLock lock(&mutex_);
    FlushBatch();
    if (trick_ == 0) {
      SetLive(false);
      SetTrick(-1);
    }
  }
  if (!server_.HasClients())
    return true;
  for (int t = 0; !server_.QueuesEmpty(); t += 5) {
    if (t >= timeout_ms)
      return false;
    cCondWait::SleepMs(5);
  }
  int r = server_.Rpc("FLUSH " + std::to_string(std::min(timeout_ms, 50)) + " " +
                          std::to_string(server_.StreamPos()) + " " +
                          std::to_string(server_.Frames()),
                      kFlushTimeoutMs);
  return r <= 0;
}

#if VDRVERSNUM >= 20803
bool cMpvfeDevice::DrainDevice()
{
  return Drain(50);
}
#else
bool cMpvfeDevice::Flush(int TimeoutMs)
{
  return Drain(TimeoutMs);
}
#endif

} // namespace mpvfe
