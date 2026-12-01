#include "microphone_lease.h"

namespace crossdesk {
namespace {
constexpr auto kLeaseTimeout = std::chrono::seconds(5);
}

MicrophoneStatus MicrophoneLease::Snapshot(const std::string& recipient) const {
  MicrophoneStatus status{};
  status.revision = revision_;
  status.state = MicrophoneState::idle;
  if (owner_) {
    status.owner_is_self = owner_->remote_id == recipient;
    status.state = status.owner_is_self ? MicrophoneState::active : MicrophoneState::busy;
    CopyWireText(status.owner_name, owner_->display_name);
  }
  return status;
}

MicrophoneUpdate MicrophoneLease::Reply(const std::string& id) const {
  return {false, {{id, Snapshot(id)}}};
}

MicrophoneUpdate MicrophoneLease::Changed() {
  ++revision_;
  MicrophoneUpdate update;
  update.changed = true;
  for (const auto& id : subscribers_) update.notifications.emplace_back(id, Snapshot(id));
  return update;
}

MicrophoneUpdate MicrophoneLease::Enable(const std::string& id, const std::string& name,
                                         Time now) {
  Subscribe(id);
  if (owner_) return Reply(id);
  owner_ = MicrophoneOwnerInfo{id, name.empty() ? id : name};
  last_audio_ = now;
  return Changed();
}

MicrophoneUpdate MicrophoneLease::ForceRelease() {
  if (!owner_) return {};
  owner_.reset();
  return Changed();
}

MicrophoneUpdate MicrophoneLease::Disable(const std::string& id) {
  return owner_ && owner_->remote_id == id ? ForceRelease() : Reply(id);
}

MicrophoneUpdate MicrophoneLease::OnDisconnect(const std::string& id) {
  subscribers_.erase(id);
  if (owner_ && owner_->remote_id == id) return ForceRelease();
  return {};
}

bool MicrophoneLease::AcceptAudio(const std::string& id, Time now) {
  if (!owner_ || owner_->remote_id != id || now - last_audio_ >= kLeaseTimeout) return false;
  last_audio_ = now;
  return true;
}

MicrophoneUpdate MicrophoneLease::Tick(Time now) {
  if (owner_ && now - last_audio_ >= kLeaseTimeout) return ForceRelease();
  return {};
}

}  // namespace crossdesk
