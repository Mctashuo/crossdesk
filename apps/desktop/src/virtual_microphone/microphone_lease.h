#pragma once

#include <chrono>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <remote_action.h>

namespace crossdesk {

struct MicrophoneOwnerInfo {
  std::string remote_id;
  std::string display_name;
};

struct MicrophoneUpdate {
  bool changed = false;
  std::vector<std::pair<std::string, MicrophoneStatus>> notifications;
};

// Serialized by its caller. Unsolicited notifications carry request_id zero.
class MicrophoneLease {
 public:
  using Time = std::chrono::steady_clock::time_point;

  void Subscribe(const std::string& id) { subscribers_.insert(id); }
  MicrophoneUpdate Enable(const std::string& id, const std::string& name, Time now);
  MicrophoneUpdate Disable(const std::string& id);
  MicrophoneUpdate OnDisconnect(const std::string& id);
  MicrophoneUpdate ForceRelease();
  bool AcceptAudio(const std::string& id, Time now);
  MicrophoneUpdate Tick(Time now);
  MicrophoneUpdate Reply(const std::string& id) const;
  // Also used for a change in availability without an owner transition.
  MicrophoneUpdate Changed();
  const std::optional<MicrophoneOwnerInfo>& Owner() const { return owner_; }
  uint32_t revision() const { return revision_; }

 private:
  MicrophoneStatus Snapshot(const std::string& recipient) const;
  std::set<std::string> subscribers_;
  std::optional<MicrophoneOwnerInfo> owner_;
  Time last_audio_{};
  uint32_t revision_ = 0;
};

}  // namespace crossdesk
