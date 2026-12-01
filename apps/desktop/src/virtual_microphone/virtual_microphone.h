#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace crossdesk {

enum class VirtualMicrophoneState { ready, driver_missing, failed, unsupported };

class VirtualMicrophone {
 public:
  virtual ~VirtualMicrophone() = default;
  // Open/Write report device errors through State(). State() is a cheap
  // snapshot suitable for the application tick.
  virtual void Open() = 0;
  // The host passes admitted PCM directly here. The IPC backend should Push
  // it into a per-open MicrophoneJitterBuffer; the device clock drives Pull.
  virtual void Write(const int16_t* samples, size_t count) = 0;
  // Discard this owner's queued audio and return the device to silence.
  virtual void Close() = 0;
  virtual void Reprobe() {}
  virtual VirtualMicrophoneState State() const = 0;
};

std::unique_ptr<VirtualMicrophone> CreateVirtualMicrophone();

}  // namespace crossdesk
