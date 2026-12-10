/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-03
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MUTED_AUDIO_TAP_H_
#define _MUTED_AUDIO_TAP_H_

#include <atomic>
#include <chrono>
#include <thread>
#include <CoreAudio/CoreAudio.h>

#include "speaker_capturer.h"

struct SDL_AudioStream;

namespace crossdesk {

class MutedAudioTap {
 public:
  ~MutedAudioTap();
  bool Start(SpeakerCapturer::speaker_data_cb callback);
  void Stop();
  bool IsRunning(std::chrono::milliseconds callback_timeout) const;

 private:
  void Deliver();
  AudioObjectID tap_ = kAudioObjectUnknown;
  AudioObjectID aggregate_ = kAudioObjectUnknown;
  AudioDeviceIOProcID io_ = nullptr;
  SDL_AudioStream* pcm_ = nullptr;
  std::atomic<bool> running_{false};
  std::atomic<std::chrono::steady_clock::time_point> last_io_{};
  std::thread delivery_;
  SpeakerCapturer::speaker_data_cb callback_;
};

}  // namespace crossdesk

#endif
