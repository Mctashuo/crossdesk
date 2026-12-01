#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace crossdesk {

class MacVoiceIO {
 public:
  using SendFrame = std::function<bool(const char*, size_t)>;
  // Pass a null playback gate for input-only VPIO with SDL playback. A supplied
  // gate outlives this object. Destruction stops I/O and joins the sender.
  MacVoiceIO(std::shared_ptr<const std::atomic<bool>> permit,
             const std::atomic<bool>* playback_allowed, SendFrame send);
  ~MacVoiceIO();
  bool Authorized() const;
  bool Running() const;
  std::string Failure() const;
  // Serialized by the caller's audio_delivery_mutex_ (single producer).
  bool TryPushPlayback(const char* pcm, size_t bytes);
  void DiscardPlayback();

 private:
  struct Impl;
  std::unique_ptr<Impl> io_;
};

}  // namespace crossdesk
