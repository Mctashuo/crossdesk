#include "microphone_lease.h"

#include <cstdlib>
#include <iostream>

using namespace crossdesk;
using namespace std::chrono_literals;

namespace {
void Check(bool condition, const char* message) {
  if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}
}

int main() {
  MicrophoneLease lease;
  MicrophoneLease::Time now{};
  lease.Subscribe("a");
  lease.Subscribe("b");
  auto update = lease.Enable("a", "Alice", now);
  Check(update.changed && lease.revision() == 1 && update.notifications.size() == 2,
        "first acquisition must notify both controllers");
  for (const auto& [id, s] : update.notifications) {
    const bool self = id == "a";
    Check(s.state == (self ? MicrophoneState::active : MicrophoneState::busy) &&
          s.owner_is_self == self && std::string(s.owner_name) == "Alice" &&
          s.revision == 1 && s.request_id == 0, "recipient-specific ownership");
  }
  Check(!lease.Enable("a", "Alice", now + 4s).changed, "duplicate enable");
  update = lease.Enable("b", "Bob", now + 4s);
  Check(!update.changed && update.notifications.size() == 1 &&
        update.notifications.front().second.state == MicrophoneState::busy, "contention");
  Check(!lease.Disable("b").changed && !lease.AcceptAudio("b", now + 4s) &&
        lease.revision() == 1, "non-owner cannot modify lease");
  Check(lease.AcceptAudio("a", now + 4s) && !lease.Tick(now + 8999ms).changed, "audio renews lease");
  Check(!lease.AcceptAudio("a", now + 9s), "late audio cannot revive lease");
  update = lease.Tick(now + 9s);
  Check(update.changed && lease.revision() == 2 && !lease.Owner(), "five-second timeout");
  for (const auto& [id, s] : update.notifications)
    Check(s.state == MicrophoneState::idle && !s.owner_is_self && !s.owner_name[0] &&
          s.revision == 2, "idle broadcast");
  Check(lease.Enable("b", "Bob", now + 10s).changed && lease.Disable("b").changed &&
        lease.revision() == 4, "explicit release");
  lease.Enable("a", "Alice", now + 11s);
  update = lease.OnDisconnect("a");
  Check(update.changed && update.notifications.size() == 1 && update.notifications[0].first == "b" &&
        update.notifications[0].second.state == MicrophoneState::idle && lease.revision() == 6,
        "disconnect must notify only surviving peers");
  Check(!lease.OnDisconnect("a").changed && !lease.ForceRelease().changed, "idempotent release");
  lease.Enable("b", "", now + 12s);
  Check(lease.Owner()->display_name == "b" && lease.ForceRelease().changed &&
        !lease.AcceptAudio("b", now + 12s) && lease.revision() == 8, "local release");
}
