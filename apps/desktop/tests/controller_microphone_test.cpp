#include "runtime/controller_microphone.h"

#include <iostream>
#include <stdexcept>

namespace {
using namespace crossdesk;

void Check(bool condition, const char* description) {
  if (!condition) throw std::runtime_error(description);
}

MicrophoneStatus Status(MicrophoneState state, bool self = false, uint32_t id = 0) {
  MicrophoneStatus result{};
  result.state = state;
  result.owner_is_self = self;
  result.request_id = id;
  CopyWireText(result.owner_name, "other Mac");
  CopyWireText(result.reason, "device failed");
  return result;
}

void Grant(ControllerMicrophone& mic, uint32_t request) {
  mic.Begin();
  Check(mic.Wanted() && !mic.Granted(), "permission pending");
  mic.Sent(request);
  mic.Status(Status(MicrophoneState::starting, true, request));
  Check(!mic.Granted() && mic.View().button == MicrophoneButton::starting, "starting cannot record");
  mic.Status(Status(MicrophoneState::active, true));
  Check(mic.Granted() && mic.View().button == MicrophoneButton::starting, "wait for hardware");
  mic.CaptureStarted();
  Check(mic.View().button == MicrophoneButton::on, "granted owner recording");
}

void TerminalStatuses() {
  struct Case { MicrophoneState state; MicrophoneIssue issue; MicrophoneButton button; };
  const Case cases[] = {
      {MicrophoneState::busy, MicrophoneIssue::busy, MicrophoneButton::unavailable},
      {MicrophoneState::active, MicrophoneIssue::busy, MicrophoneButton::unavailable},
      {MicrophoneState::denied, MicrophoneIssue::host_denied, MicrophoneButton::unavailable},
      {MicrophoneState::unsupported, MicrophoneIssue::unsupported, MicrophoneButton::unavailable},
      {MicrophoneState::driver_missing, MicrophoneIssue::driver_missing, MicrophoneButton::unavailable},
      {MicrophoneState::failed, MicrophoneIssue::failed, MicrophoneButton::off},
      {MicrophoneState::idle, MicrophoneIssue::stopped_by_host, MicrophoneButton::off},
  };
  for (auto [state, issue, button] : cases) {
    ControllerMicrophone mic;
    Grant(mic, 17);
    const auto revision = mic.View().revision;
    const auto permit = mic.CapturePermit();
    mic.Status(Status(state));
    Check(!permit->load(), "transport revocation must reach the audio thread before UI tick");
    const auto& view = mic.View();
    Check(!mic.Wanted() && !mic.Granted() && view.issue == issue && view.button == button,
          "terminal mapping or capture not stopped");
    Check(view.revision > revision, "missing UI state change");
    Check(view.owner_name == (issue == MicrophoneIssue::busy ? "other Mac" : ""), "owner name");
    Check(view.reason == (issue == MicrophoneIssue::failed ? "device failed" : ""), "failure reason");
    mic.Status(Status(MicrophoneState::active, true, 17));
    Check(!mic.Granted(), "late grant revived a stopped microphone");
  }
}

void EnableDeadline() {
  using namespace std::chrono_literals;
  ControllerMicrophone mic;
  const ControllerMicrophone::Clock::time_point now{};
  mic.Begin();
  Check(!mic.ExpireEnable(now + 20s), "permission dialog has no enable deadline");
  mic.Sent(21, now);
  mic.Status(Status(MicrophoneState::active, true, 20));
  Check(!mic.ExpireEnable(now + 9999ms) && mic.Wanted(), "early enable timeout");
  Check(mic.ExpireEnable(now + 10s) && !mic.Request() && mic.View().button == MicrophoneButton::off &&
        mic.View().issue == MicrophoneIssue::failed && mic.View().reason == "enable timeout",
        "expiry must release once and report timeout");
  mic.Status(Status(MicrophoneState::active, true, 21));
  Check(!mic.Granted() && !mic.ExpireEnable(now + 11s), "late grant or duplicate release");
  mic.Begin();
  mic.Sent(22, now);
  mic.Status(Status(MicrophoneState::active, true, 22));
  Check(!mic.ExpireEnable(now + 10s) && mic.Granted(), "acknowledged enable timed out");
}

void AttemptsAndDisconnect() {
  auto a = std::make_shared<ControllerMicrophone>();
  auto b = std::make_shared<ControllerMicrophone>();
  auto& first = *a;
  auto& second = *b;
  std::shared_ptr<ControllerMicrophone> selected;
  bool disable = false;
  auto release = [&](ControllerMicrophone& previous) {
    Check(selected.get() == &previous, "release must precede selection");
    const bool was_wanted = previous.Wanted();
    disable = previous.Stop();
    return was_wanted;
  };
  Check(SelectMicrophoneForToggle(selected, a, release), "select first session");
  first.Status(Status(MicrophoneState::active, true));
  Check(!first.Wanted() && !first.Granted(), "unsolicited grant");
  first.Begin();
  Check(!SelectMicrophoneForToggle(selected, a, release) && disable &&
        first.View().button == MicrophoneButton::off, "second toggle cancels before permission");
  Check(SelectMicrophoneForToggle(selected, a, release), "reselect after cancel");
  first.Begin();
  first.Stop(MicrophoneIssue::no_permission);
  Check(!first.Request() && first.View().issue == MicrophoneIssue::no_permission, "TCC denied");
  Grant(first, 6);
  const auto first_permit = first.CapturePermit();
  Check(SelectMicrophoneForToggle(selected, b, release), "select second session");
  Check(selected == b && !first.Granted() && !*first_permit, "release first before requesting second");
  Grant(second, 9);
  first.Status(Status(MicrophoneState::active, true, 6));
  Check(!first.Wanted() && !first.Granted() && second.Granted(), "session handoff");

  second.CapabilityChanged(false);
  Check(!second.Granted() && second.View().issue == MicrophoneIssue::host_denied, "host revoked permission");
  second.Stop();  // Disconnect. The same endpoint may reconnect before the next UI tick.
  second.CapabilityChanged(true);
  second.Status(Status(MicrophoneState::active, true, 9));
  Check(second.View().button == MicrophoneButton::off && !second.Granted(), "reconnect is muted");
  second.Begin();
  second.Sent(11);
  second.Status(Status(MicrophoneState::active, true, 9));
  second.Status(Status(MicrophoneState::idle, false, 10));
  Check(second.Wanted() && !second.Granted(), "stale replies affected new attempt");
  second.Status(Status(MicrophoneState::active, true, 11));
  Check(second.Granted(), "direct active reply");
  second.Status(Status(MicrophoneState::starting, true));
  Check(!second.Granted() && second.Wanted(), "stop capture while host restarts");
  Check(!SelectMicrophoneForToggle(selected, b, release) && !selected && !second.Wanted(),
        "toggle off cancels starting attempt");

  second.Begin();
  second.Sent(12);
  selected = b;
  disable = false;
  Check(!SelectMicrophoneForToggle(selected, b, release) && disable && !selected &&
        second.View().button == MicrophoneButton::off, "pending request cancellation sends disable");
  second.Status(Status(MicrophoneState::active, true, 12));
  Check(!second.Granted(), "cancelled request received a late grant");

  second.Begin();
  second.Sent(13);
  second.Status(Status(MicrophoneState::idle));
  Check(!second.Wanted() && second.View().issue == MicrophoneIssue::stopped_by_host,
        "host stop cancels pending grant");
}

}  // namespace

int main() try {
  EnableDeadline();
  TerminalStatuses();
  AttemptsAndDisconnect();
  std::cout << "Controller microphone: PASS\n";
  return 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
