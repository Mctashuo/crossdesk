#include "runtime/controller_microphone.h"

#ifdef __APPLE__
#include <utility>

namespace crossdesk {

void ControllerMicrophone::Set(MicrophoneButton button, MicrophoneIssue issue,
                               std::string owner, std::string reason) {
  if (view_.button == button && view_.issue == issue && view_.owner_name == owner &&
      view_.reason == reason) return;
  view_ = {button, issue, std::move(owner), std::move(reason), view_.revision + 1};
}

void ControllerMicrophone::RevokePermit() {
  if (permit_) permit_->store(false);
  permit_.reset();
}

void ControllerMicrophone::Begin() {
  request_ = 0;
  acknowledged_ = false;
  RevokePermit();
  Set(MicrophoneButton::starting);
}

void ControllerMicrophone::Sent(uint32_t request, Clock::time_point now) {
  request_ = request;
  enable_deadline_ = now + std::chrono::seconds(10);
}

bool ControllerMicrophone::ExpireEnable(Clock::time_point now) {
  if (!request_ || acknowledged_ || now < enable_deadline_) return false;
  return Stop(MicrophoneIssue::failed, "enable timeout");
}

bool ControllerMicrophone::Stop(MicrophoneIssue issue, std::string detail) {
  const bool disable = request_ != 0 ||
      (view_.button == MicrophoneButton::starting && issue == MicrophoneIssue::none);
  request_ = 0;
  acknowledged_ = false;
  RevokePermit();
  const bool unavailable = issue == MicrophoneIssue::no_permission ||
      issue == MicrophoneIssue::host_denied || issue == MicrophoneIssue::driver_missing ||
      issue == MicrophoneIssue::busy || issue == MicrophoneIssue::unsupported;
  const auto button = unavailable ? MicrophoneButton::unavailable : MicrophoneButton::off;
  if (issue == MicrophoneIssue::busy) Set(button, issue, std::move(detail));
  else Set(button, issue, {}, std::move(detail));
  return disable;
}

void ControllerMicrophone::CapabilityChanged(bool available) {
  ++view_.revision;
  if (!available && Wanted()) Stop(MicrophoneIssue::host_denied);
  if (available && (view_.issue == MicrophoneIssue::host_denied ||
                    view_.issue == MicrophoneIssue::unsupported)) Stop();
}

void ControllerMicrophone::CaptureStarted() {
  if (Granted()) Set(MicrophoneButton::on);
}

void ControllerMicrophone::Status(const MicrophoneStatus& status) {
  if (status.request_id && status.request_id != request_) return;
  if (status.request_id) acknowledged_ = true;
  switch (status.state) {
    case MicrophoneState::starting:
    case MicrophoneState::active:
      if (!status.owner_is_self && status.state == MicrophoneState::active) {
        Stop(MicrophoneIssue::busy, status.owner_name);
      } else if (Wanted() && acknowledged_) {
        if (status.state == MicrophoneState::starting) {
          RevokePermit();
          Set(MicrophoneButton::starting);
        } else if (!Granted()) {
          permit_ = std::make_shared<std::atomic<bool>>(true);
        }
      }
      break;
    case MicrophoneState::idle:
      if (Wanted()) {
        Stop(MicrophoneIssue::stopped_by_host);
      } else if (view_.button == MicrophoneButton::unavailable &&
                 view_.issue != MicrophoneIssue::no_permission) {
        Stop();
      }
      break;
    case MicrophoneState::denied: Stop(MicrophoneIssue::host_denied); break;
    case MicrophoneState::driver_missing: Stop(MicrophoneIssue::driver_missing); break;
    case MicrophoneState::busy: Stop(MicrophoneIssue::busy, status.owner_name); break;
    case MicrophoneState::unsupported: Stop(MicrophoneIssue::unsupported); break;
    case MicrophoneState::failed: Stop(MicrophoneIssue::failed, status.reason); break;
  }
}

}  // namespace crossdesk
#endif
