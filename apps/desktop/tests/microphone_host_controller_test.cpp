#include "microphone_host_controller.h"

#include <algorithm>
#include <cstdlib>
#ifdef __APPLE__
#include <sys/stat.h>
#endif
#include <iostream>

using namespace crossdesk;
using namespace std::chrono_literals;

namespace {
void Check(bool condition, const char* message) {
  if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}

class RecordingMicrophone final : public VirtualMicrophone {
 public:
  void Open() override {
    ++opens;
    if (fail_on_open) state = VirtualMicrophoneState::failed;
  }
  void Write(const int16_t* samples, size_t count) override {
    written.insert(written.end(), samples, samples + count);
  }
  void Close() override { ++closes; }
  VirtualMicrophoneState State() const override { return state; }
  VirtualMicrophoneState state = VirtualMicrophoneState::ready;
  void Reprobe() override { ++probes; }
  int opens = 0, closes = 0, probes = 0;
  bool fail_on_open = false;
  std::vector<int16_t> written;
};

MicrophoneStatus Status(const MicrophoneUpdate& update, const std::string& id) {
  for (auto it = update.notifications.rbegin(); it != update.notifications.rend(); ++it)
    if (it->first == id) return it->second;
  std::cerr << "missing notification for " << id << '\n';
  std::exit(1);
}

void TestPermissionSave() {
  MicrophoneHostController host(std::make_unique<RecordingMicrophone>());
  host.SetAllowed(true);
  host.Command("owner", "owner", {MicrophoneCommandFlag::enable, 1});
  Check(host.Owner().has_value(), "permission fixture has a lease");
  MicrophoneUpdate broadcast;
  auto apply = [&](bool allowed) { broadcast = host.SetAllowed(allowed); };
  auto failSave = [&](bool) {
    Check(!host.Owner() && !host.Allowed(), "revoke before persistence");
    Check(Status(broadcast, "owner").state == MicrophoneState::denied, "notify owner before saving");
    Check(Status(host.Command("other", "other", {MicrophoneCommandFlag::enable, 2}), "other").state ==
          MicrophoneState::denied, "new requests denied during save");
    return false;
  };
  Check(!SaveMicrophonePermission(false, failSave, apply), "failed revocation save reported success");
  Check(!SaveMicrophonePermission(true, failSave, apply) && !host.Allowed(),
        "failed grant save enabled microphone");
  auto save = [&](bool) { return !host.Allowed(); };
  Check(SaveMicrophonePermission(false, save, apply), "retry persisting revocation");
  Check(SaveMicrophonePermission(true, save, apply) && host.Allowed(), "grant after successful save");
}

}

int main() {
  TestPermissionSave();
  using Flag = MicrophoneCommandFlag;
  using State = MicrophoneState;
  MicrophoneLease::Time now{};
  auto fake = std::make_unique<RecordingMicrophone>();
  auto& device = *fake;
  MicrophoneHostController host(std::move(fake), [&] { return now; });
  auto command = [&](const char* id, Flag flag, unsigned request) {
    return host.Command(id, std::string_view(id) == "a" ? "Alice" : "Bob", {flag, request});
  };
  Check(Status(command("a", Flag::enable, 1), "a").state == State::denied, "default off");
  device.state = VirtualMicrophoneState::unsupported;
  host.SetAllowed(true);
  Check(Status(command("a", Flag::query, 2), "a").state == State::unsupported, "unsupported platform");
  device.state = VirtualMicrophoneState::driver_missing;
  Check(Status(command("a", Flag::enable, 3), "a").state == State::driver_missing, "missing driver");
  device.state = VirtualMicrophoneState::failed;
  auto s = Status(command("a", Flag::enable, 4), "a");
  Check(s.state == State::failed && s.reason[0] && !device.opens, "failed device");
  Check(host.SetAllowed(false).notifications.size() == 1, "only command senders receive status");
  host.SetAllowed(true);
  command("b", Flag::query, 1);
  device.state = VirtualMicrophoneState::ready;
  auto update = command("a", Flag::enable, 5);
  s = Status(update, "a");
  Check(s.state == State::active && s.owner_is_self && s.request_id == 5, "enable reply");
  Check(!host.BeginComponentChange(), "component change allowed during a lease");
  const auto other = Status(update, "b");
  Check(other.state == State::busy && !other.owner_is_self && std::string(other.owner_name) == "Alice" &&
        other.request_id == 0 && other.revision == s.revision, "observer broadcast");
  Check(Status(command("b", Flag::enable, 6), "b").state == State::busy && device.opens == 1, "busy reply");
  const int16_t pcm[] = {0, 32767, -32768};
  host.Audio("b", pcm, 3);
  Check(device.written.empty(), "foreign audio reached device");
  host.Audio("a", pcm, 3);
  Check(device.written == std::vector<int16_t>({0, 32767, -32768}), "PCM did not arrive intact");
  update = host.OnDisconnect("a");
  Check(update.notifications.size() == 1 && Status(update, "b").state == State::idle &&
        device.closes == 1 && !host.Owner(), "disconnect closes and broadcasts idle");
  Check(host.BeginComponentChange() && !host.BeginComponentChange(), "exclusive component operation");
  Check(Status(command("b", Flag::enable, 7), "b").state == State::busy && !host.Owner(),
        "lease granted while waiting for authorization");
  device.state = VirtualMicrophoneState::driver_missing;
  update = host.EndComponentChange();
  Check(device.probes == 1 && Status(update, "b").state == State::driver_missing,
        "completion must reprobe and notify connected controllers");
  device.state = VirtualMicrophoneState::ready;
  command("b", Flag::enable, 7);
  update = host.SetAllowed(false);
  Check(Status(update, "b").state == State::denied && !host.Owner() && device.closes == 2,
        "disable preference releases and notifies owner");
  host.Audio("b", pcm, 3);
  Check(device.written.size() == 3, "audio after revocation");
  update = host.SetAllowed(true);
  Check(update.notifications.size() == 1 && update.notifications.front().first == "b",
        "disconnected controller must subscribe again");
  command("b", Flag::enable, 8);
  now += 5s;
  Check(Status(host.Tick(), "b").state == State::idle && device.closes == 3, "clock-driven timeout");
  command("b", Flag::enable, 9);
  Check(Status(host.ForceRelease(), "b").state == State::idle && device.closes == 4, "local release");
  device.fail_on_open = true;
  Check(Status(command("b", Flag::enable, 10), "b").state == State::failed &&
        !host.Owner() && device.closes == 5, "partial open must clean up");
  device.fail_on_open = false;
  device.state = VirtualMicrophoneState::ready;
  command("b", Flag::enable, 11);
  command("a", Flag::query, 11);
  now += 5s;
  update = command("a", Flag::enable, 12);
  Check(update.notifications.size() == 3 && update.notifications.front().first == "b" &&
        std::count_if(update.notifications.begin(), update.notifications.end(),
                      [](const auto& message) { return message.first == "a"; }) == 1 &&
        Status(update, "b").state == State::busy && update.notifications.front().second.state == State::idle &&
        update.notifications.front().second.request_id == 0 &&
        Status(update, "a").revision == update.notifications.front().second.revision + 1 &&
        Status(update, "a").state == State::active && Status(update, "a").request_id == 12,
        "expiry and immediate new grant have separate revisions");
  device.state = VirtualMicrophoneState::failed;
  Check(Status(host.Audio("a", pcm, 3), "a").state == State::failed &&
        device.written.size() == 3 && !host.Owner(), "device failure revokes open lease");

  auto platform_device = CreateVirtualMicrophone();
#ifdef __APPLE__
  struct stat bundle{};
  bool installed = stat("/Library/Audio/Plug-Ins/HAL/CrossDeskMicrophone.driver", &bundle) == 0 &&
                   S_ISDIR(bundle.st_mode);
  Check(platform_device->State() == (installed ? VirtualMicrophoneState::ready
                                               : VirtualMicrophoneState::driver_missing), "macOS factory");
#else
  Check(platform_device->State() == VirtualMicrophoneState::unsupported, "unsupported platform factory");
#endif
}
