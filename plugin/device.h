// SPDX-License-Identifier: GPL-2.0-or-later
//
// The VDR output device of the mpvfe plugin: VDR's players feed it, it
// hands the stream and the play state to the remote clients (server.h).
// The protocol sequences (DISCARD, TRICKSPEED, still pictures, FLUSH) are
// those of xineliboutput, so existing clients work unchanged
// (docs/protocol.md); with clients that report their position (CLOCK)
// GetSTC() and Poll() answer locally (docs/server-plugin.md).
#pragma once

#include <vdr/device.h>
#include <vdr/thread.h>

#include <cstdint>
#include <string>
#include <vector>

namespace mpvfe {

class cServer;

class cMpvfeDevice : public cDevice {
public:
  cMpvfeDevice(cServer &server, int osd_width, int osd_height);
  ~cMpvfeDevice() override;

  cServer &Server() { return server_; }

  bool HasDecoder() const override { return true; }
  bool CanReplay() const override { return true; }
  bool SetPlayMode(ePlayMode PlayMode) override;
  int64_t GetSTC() override;
  void TrickSpeed(int Speed, bool Forward) override;
  void Clear() override;
  void Play() override;
  void Freeze() override;
  void StillPicture(const uchar *Data, int Length) override;
  bool Poll(cPoller &Poller, int TimeoutMs = 0) override;
#if VDRVERSNUM >= 20803
protected:
  bool DrainDevice() override;
public:
#else
  bool Flush(int TimeoutMs = 0) override;
#endif
  void GetOsdSize(int &Width, int &Height, double &PixelAspect) override;
  void SetVolumeDevice(int Volume) override;

protected:
  void MakePrimaryDevice(bool On) override;
  int PlayVideo(const uchar *Data, int Length) override;
  int PlayAudio(const uchar *Data, int Length, uchar Id) override;
  int PlayTsVideo(const uchar *Data, int Length) override;
  int PlayTsAudio(const uchar *Data, int Length) override;
  int PlayTs(const uchar *Data, int Length, bool VideoOnly = false) override;

private:
  // Whether the clients take one more frame now: queue room and, for a
  // client with PACE, not too far ahead of its picture. VDR's replay calls
  // Poll() only after the device refused data, so the Play functions
  // refuse at the start of a video frame when this is false. The rest of a
  // picture (`same_picture`: the second field of an interlaced one) is not
  // held back by PACE: split from its first field, the client could not
  // decode it.
  bool ClientsReady(bool same_picture = false);
  // Whether the video PES starting in this TS packet continues the last
  // picture handed out (I-frame trick play).
  bool ContinuesPicture(const uchar *Data);
  // PID whose payload starts mark a frame for flow control: the video,
  // or every elementary stream without video.
  bool FrameStartPid(int pid);
  cServer &server_;
  int osd_w_, osd_h_;

  cMutex mutex_;              // play state
  ePlayMode play_mode_ = pmNone;
  int trick_ = -1;            // VDR's trick speed; -1 = normal play, 0 = pause
  bool no_audio_ = false;     // trick play without audio
  bool skip_audio_ = false;   // still picture
  bool live_ = false;
  int novideo_ = -1;
  uint64_t last_clear_pos_ = ~uint64_t(0);
  int64_t last_stc_ = -1;
  uint64_t still_shown_ms_ = 0;

  cMutex batch_mutex_;        // TS packets collected before they are queued
  std::vector<uint8_t> batch_;

  void Batch(const uchar *ts);
  void FlushBatch();
  void DiscardBatch();

  void SetTrick(int Speed);            // xineliboutput's TrickSpeed()
  void Discard();                      // DISCARD (once per stream position)
  void SetLive(bool on);
  void SetNoVideo(bool on);
  bool Drain(int timeout_ms);
};

} // namespace mpvfe
