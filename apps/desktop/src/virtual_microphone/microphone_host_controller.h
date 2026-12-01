#pragma once

#include <functional>

#include "microphone_lease.h"
#include "virtual_microphone.h"

namespace crossdesk {

// The UI commits grants before advertising them. Revocation and its notifications
// must finish even when the settings file cannot be written.
template <typename Persist, typename Apply>
bool SaveMicrophonePermission(bool allowed, Persist persist, Apply apply) {
  if (!allowed) {
    apply(false);
    return persist(false);
  }
  if (!persist(true)) return false;
  apply(true);
  return true;
}

// The runtime serializes calls with admission/disconnect. Send returned
// notifications after releasing that lock; each is addressed to one peer.
class MicrophoneHostController {
 public:
  using Clock = std::function<MicrophoneLease::Time()>;
  explicit MicrophoneHostController(std::unique_ptr<VirtualMicrophone> device = CreateVirtualMicrophone(),
                                    Clock clock = std::chrono::steady_clock::now);
  ~MicrophoneHostController();
  bool Allowed() const { return allowed_; }
  MicrophoneUpdate Command(const std::string& id, const std::string& name, MicrophoneCommand command);
  MicrophoneUpdate Audio(const std::string& id, const int16_t* samples, size_t count);
  MicrophoneUpdate SetAllowed(bool allowed);
  MicrophoneUpdate OnDisconnect(const std::string& id);
  MicrophoneUpdate ForceRelease();
  MicrophoneUpdate Tick();
  // The admission lock covers both this reservation and incoming enable commands.
  bool BeginComponentChange();
  MicrophoneUpdate EndComponentChange();
  const auto& Owner() const { return lease_.Owner(); }

 private:
  MicrophoneState Availability() const;
  MicrophoneUpdate RefreshAvailability();
  MicrophoneUpdate ApplyAvailability(MicrophoneUpdate update) const;
  MicrophoneLease lease_;
  std::unique_ptr<VirtualMicrophone> device_;
  Clock clock_;
  bool allowed_ = false;
  bool changing_component_ = false;
  MicrophoneState availability_;
};
}  // namespace crossdesk
