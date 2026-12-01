#include "microphone_host_controller.h"

#include <algorithm>
#include <iterator>

namespace crossdesk {

MicrophoneHostController::MicrophoneHostController(std::unique_ptr<VirtualMicrophone> device, Clock clock)
    : device_(std::move(device)), clock_(std::move(clock)), availability_(Availability()) {}

MicrophoneHostController::~MicrophoneHostController() {
  if (lease_.Owner()) device_->Close();
}

MicrophoneState MicrophoneHostController::Availability() const {
  const auto state = device_->State();
  if (state == VirtualMicrophoneState::unsupported) return MicrophoneState::unsupported;
  if (!allowed_) return MicrophoneState::denied;
  if (changing_component_) return MicrophoneState::busy;
  if (state == VirtualMicrophoneState::driver_missing) return MicrophoneState::driver_missing;
  if (state == VirtualMicrophoneState::failed) return MicrophoneState::failed;
  return MicrophoneState::idle;
}

MicrophoneUpdate MicrophoneHostController::ApplyAvailability(MicrophoneUpdate update) const {
  if (availability_ != MicrophoneState::idle) {
    for (auto& [id, status] : update.notifications) {
      status.state = availability_;
      if (availability_ == MicrophoneState::failed) CopyWireText(status.reason, "device_failed");
    }
  }
  return update;
}

MicrophoneUpdate MicrophoneHostController::RefreshAvailability() {
  const auto current = Availability();
  if (current == availability_) return {};
  availability_ = current;
  return ApplyAvailability(lease_.Owner() ? ForceRelease() : lease_.Changed());
}

bool MicrophoneHostController::BeginComponentChange() {
  if (changing_component_ || lease_.Owner()) return false;
  changing_component_ = true;
  return true;
}

MicrophoneUpdate MicrophoneHostController::EndComponentChange() {
  device_->Reprobe();
  changing_component_ = false;
  availability_ = Availability();
  return ApplyAvailability(lease_.Changed());
}

MicrophoneUpdate MicrophoneHostController::SetAllowed(bool allowed) {
  allowed_ = allowed;
  return RefreshAvailability();
}

MicrophoneUpdate MicrophoneHostController::Command(const std::string& id, const std::string& name,
                                                  MicrophoneCommand command) {
  lease_.Subscribe(id);
  auto previous = Tick();
  MicrophoneUpdate update;
  if (availability_ == MicrophoneState::idle) {
    if (command.flag == MicrophoneCommandFlag::enable && !lease_.Owner()) {
      device_->Open();
      if (device_->State() == VirtualMicrophoneState::ready) {
        update = lease_.Enable(id, name, clock_());
      } else {
        update = RefreshAvailability();
        device_->Close();
      }
    } else if (command.flag == MicrophoneCommandFlag::disable && lease_.Owner() &&
               lease_.Owner()->remote_id == id) {
      update = ForceRelease();
    }
  }
  if (!update.changed) {
    update = previous.changed ? std::move(previous) : ApplyAvailability(lease_.Reply(id));
    previous = {};
  }
  for (auto& [recipient, status] : update.notifications)
    if (recipient == id) status.request_id = command.request_id;
  if (!previous.changed) return update;
  // A timeout/device recovery and a new grant can occur in the same call.
  // Observers see both transitions. An intermediate idle would cancel the
  // requester's pending enable before its matching active reply arrives.
  auto& prior = previous.notifications;
  prior.erase(std::remove_if(prior.begin(), prior.end(), [&](const auto& entry) {
    return entry.first == id;
  }), prior.end());
  previous.notifications.insert(previous.notifications.end(),
      std::make_move_iterator(update.notifications.begin()),
      std::make_move_iterator(update.notifications.end()));
  return previous;
}

MicrophoneUpdate MicrophoneHostController::Audio(const std::string& id, const int16_t* samples,
                                                size_t count) {
  if (!samples || !count || !lease_.AcceptAudio(id, clock_())) return {};
  auto update = RefreshAvailability();
  if (update.changed) return update;
  device_->Write(samples, count);
  return RefreshAvailability();
}

MicrophoneUpdate MicrophoneHostController::ForceRelease() {
  if (lease_.Owner()) device_->Close();
  return lease_.ForceRelease();
}

MicrophoneUpdate MicrophoneHostController::OnDisconnect(const std::string& id) {
  if (lease_.Owner() && lease_.Owner()->remote_id == id) device_->Close();
  return lease_.OnDisconnect(id);
}

MicrophoneUpdate MicrophoneHostController::Tick() {
  auto update = RefreshAvailability();
  if (update.changed) return update;
  update = lease_.Tick(clock_());
  if (update.changed) device_->Close();
  return update;
}

}  // namespace crossdesk
