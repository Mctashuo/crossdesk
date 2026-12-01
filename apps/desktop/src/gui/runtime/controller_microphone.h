#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <remote_action.h>

namespace crossdesk {

enum class MicrophoneButton { off, starting, on, unavailable };
enum class MicrophoneIssue {
  none,
  no_permission,    // 去本机「隐私与安全性 → 麦克风」允许访问。
  host_denied,      // 对方电脑未允许使用麦克风，请在对方的 CrossDesk 设置里开启
  driver_missing,   // 对方电脑未安装麦克风组件
  busy,             // <owner_name> 正在使用对方电脑的麦克风
  unsupported,      // 对方电脑不支持麦克风直连
  failed,           // 麦克风连接失败：<reason>
  stopped_by_host,  // 对方已断开你的麦克风
};

struct MicrophoneViewState {
  MicrophoneButton button = MicrophoneButton::off;
  MicrophoneIssue issue = MicrophoneIssue::none;
  std::string owner_name, reason;
  // SyncStreamWindow can compare this with its last painted revision on each UI tick.
  uint64_t revision = 0;
};

#ifdef __APPLE__
// Serialized by RemoteSession::microphone_mutex_. Only an explicit local toggle
// creates an intent; broadcasts and late permission/enable replies cannot create one.
class ControllerMicrophone {
 public:
  const MicrophoneViewState& View() const { return view_; }
  bool Wanted() const {
    return view_.button == MicrophoneButton::starting || view_.button == MicrophoneButton::on;
  }
  bool Granted() const { return permit_ != nullptr; }
  // Each grant has a separate lifetime, including two grants for the same
  // session between UI ticks. Audio threads only read the captured token.
  std::shared_ptr<const std::atomic<bool>> CapturePermit() const { return permit_; }
  uint32_t Request() const { return request_; }

  void Begin();
  using Clock = std::chrono::steady_clock;
  void Sent(uint32_t request, Clock::time_point now = Clock::now());
  bool ExpireEnable(Clock::time_point now = Clock::now());
  void Status(const MicrophoneStatus& status);
  void CaptureStarted();
  // Returns whether a locally initiated stop should send disable to the host.
  bool Stop(MicrophoneIssue issue = MicrophoneIssue::none, std::string detail = {});
  void CapabilityChanged(bool available);

 private:
  void Set(MicrophoneButton button, MicrophoneIssue issue = MicrophoneIssue::none,
           std::string owner = {}, std::string reason = {});
  void RevokePermit();
  MicrophoneViewState view_;
  uint32_t request_ = 0;
  bool acknowledged_ = false;
  Clock::time_point enable_deadline_{};
  std::shared_ptr<std::atomic<bool>> permit_;
};

// UI thread. Release includes cancelling pending authorization and joining the old
// sender. The new session is published only after release finishes.
template <typename Session, typename Release>
bool SelectMicrophoneForToggle(std::shared_ptr<Session>& selected,
                               const std::shared_ptr<Session>& target, Release release) {
  if (selected) {
    const auto previous = selected;
    const bool was_wanted = release(*previous);
    selected.reset();
    if (previous == target && was_wanted) return false;
  }
  selected = target;
  return true;
}

#endif

}  // namespace crossdesk
