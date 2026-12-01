#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "microphone_client.h"
#include "microphone_server.h"

using namespace crossdesk;
using namespace crossdesk::microphone;
using namespace std::chrono_literals;

namespace {
using Clock = std::chrono::steady_clock;
void Check(bool passed, const char* message) {
  if (!passed) throw std::runtime_error(message);
}

template <class F>
void Await(F condition, const char* message) {
  const auto until = Clock::now() + 3s;
  do {
    if (condition()) return;
    std::this_thread::sleep_for(2ms);
  } while (Clock::now() < until);
  Check(false, message);
}

template <class F>
void Timed(const char* name, F call) {
  auto longest = Clock::duration::zero();
  for (int i = 0; i < 100; ++i) {
    const auto start = Clock::now();
    call();
    longest = std::max(longest, Clock::now() - start);
  }
  std::cout << name << " max "
            << std::chrono::duration_cast<std::chrono::nanoseconds>(longest).count() << " ns\n";
  Check(longest < 5ms, name);
}

// The test executable is a same-uid peer, outside the installed CrossDesk.app.
bool TestPeer(int fd, const Log&) {
  uid_t uid;
  gid_t gid;
  return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid();
}

// Read real fixture modes/types with lstat. Only the owner is synthesized.
void CheckPeerPaths(const std::filesystem::path& dir) {
  const Log log("peer-path-test");
  const auto file = dir / "Installed Mac.app/Contents/MacOS/CrossDesk";
  std::filesystem::create_directories(file.parent_path());
  std::ofstream(file).close();
  static std::filesystem::path userOwnedLevel;
  auto fixtureStat = [](const char* path, struct stat* st) {
    const int rc = lstat(path, st);
    if (rc == 0) st->st_uid = userOwnedLevel == path ? 501 : 0;
    return rc;
  };
  for (const char* path : {"CrossDesk.app/Contents/MacOS/CrossDesk",
                           "/Apps/.app/Contents/MacOS/CrossDesk",
                           "/Apps/Loose/Contents/MacOS/CrossDesk",
                           "/Apps/A.app/Contents/MacOS/other",
                           "/Apps/A.app/tmp/../Contents/MacOS/CrossDesk"}) {
    Check(!checkPeerPath(path, log, [](const char*, struct stat*) -> int {
      throw std::runtime_error("invalid executable path reached lstat");
    }), "unexpected executable path shape");
  }
  auto level = file;
  for (int i = 0; i < 4; ++i, level = level.parent_path()) {
    Check(chmod(level.c_str(), 0755) == 0, "initialize fixture modes");
  }
  Check(checkPeerPath(file, log, fixtureStat), "pkg-owned path");
  if (geteuid() != 0) Check(!checkPeerPath(file, log), "user-owned app");
  level = file;
  for (int i = 0; i < 4; ++i, level = level.parent_path()) {
    userOwnedLevel = level;
    Check(!checkPeerPath(file, log, fixtureStat), "user-owned path component");
    userOwnedLevel.clear();
    for (auto mode : {0775, 0757}) {
      Check(chmod(level.c_str(), mode) == 0 && !checkPeerPath(file, log, fixtureStat),
            "writable path component");
    }
    Check(chmod(level.c_str(), 0755) == 0, "restore fixture mode");
    const auto saved = level.string() + ".saved";
    std::filesystem::rename(level, saved);
    Check(!checkPeerPath(file, log, fixtureStat), "missing path component");
    std::filesystem::create_symlink(saved, level);
    Check(!checkPeerPath(file, log, fixtureStat), "symlinked path component");
    std::filesystem::remove(level);
    std::filesystem::rename(saved, level);
  }
  std::filesystem::remove_all(dir / "Installed Mac.app");
  std::cout << "peer executable path, owner, mode and symlink checks PASS\n";
}

void CheckRing(Input& input, Ring& ring) {
  std::vector<float> data(capacity - 7);
  for (size_t i = 0; i < data.size(); ++i) data[i] = float(i) / capacity;
  std::vector<float> output(data.size() + 2, -1.f);
  auto read = [&] { input.render(output.data(), output.size(), mach_absolute_time()); };
  for (int i = 0; i < 2; ++i) {
    Check(ring.append(data.data(), data.size()) == data.size(), "ring write across wrap");
    read();
    Check(std::equal(data.begin(), data.end(), output.begin()) && output[data.size()] == 0.f &&
              output.back() == 0.f,
          "mapped PCM and underrun silence");
  }
  constexpr float old = .25f;
  Check(ring.append(data.data(), rate / 10) == rate / 10 && ring.append(&old, 1) == 0,
        "writer bounds backlog while HAL is idle");
  read();
  Check(ring.read == ring.write &&
            std::all_of(output.begin(), output.end(), [](float x) { return x == 0; }),
        "resuming HAL discards stale backlog");
  ring.append(&old, 1);
  mach_timebase_info_data_t tb{};
  mach_timebase_info(&tb);
  const uint64_t beat = ring.heartbeat.load();
  const uint64_t timeout = 500000000ull * tb.denom / tb.numer;
  input.render(output.data(), 1, beat + timeout - 1);
  Check(output[0] == old, "heartbeat live before 500 ms");
  ring.append(&old, 1);
  input.render(output.data(), 1, beat + timeout);
  Check(output[0] == 0.f && ring.read == ring.write, "500 ms timeout discards queued audio");
}

void ExerciseRing(Input& input, const char* socket) {
  Connection first;
  Check(first.connectTo(socket), "SCM_RIGHTS and mmap ACK");
  CheckRing(input, first.ring());
  constexpr float old = .25f, next = -.5f;
  first.ring().heartbeat.store(mach_absolute_time());
  first.ring().append(&old, 1);
  Connection probe;
  Check(probe.connectTo(socket, Connection::Mode::probe) && first.alive(),
        "idle probe preserves active stream");
  Connection second;
  Check(second.connectTo(socket), "new client replaces live client");
  second.ring().append(&next, 1);
  std::array<float, 2> output{};
  input.render(output.data(), output.size(), mach_absolute_time());
  Await([&] { return !first.alive(); }, "previous socket disconnected");
  Check(output[0] == next && output[1] == 0.f, "new mapping owns input");
}

void Benchmark(VirtualMicrophone& client) {
  std::array<int16_t, 480> block{};
  Timed("State", [&] { (void)client.State(); });
  Timed("Open+Close", [&] {
    client.Open();
    client.Close();
  });
  client.Open();
  Timed("Write(480)", [&] { client.Write(block.data(), block.size()); });
}
}  // namespace

int main() try {
  {
    Input input;
    Ring ring;
    ring.heartbeat.store(mach_absolute_time());
    input.setRing(&ring);
    CheckRing(input, ring);
    input.setRing(nullptr);
    std::cout << "in-process ring wrap, underrun and 500 ms heartbeat boundary PASS\n";
  }
  char dir[] = "/tmp/crossdesk-mic-XXXXXX";
  Check(mkdtemp(dir) != nullptr, "temporary directory");
  const auto socket = std::string(dir) + "/mic.sock";
  const auto bundle = std::string(dir) + "/test.driver";
  struct Cleanup {
    const char* dir;
    const std::string& bundle;
    ~Cleanup() {
      rmdir(bundle.c_str());
      rmdir(dir);
    }
  } cleanup{dir, bundle};
  CheckPeerPaths(dir);
  {
    auto client = makeClient(socket.c_str(), bundle.c_str());
    Check(client->State() == VirtualMicrophoneState::driver_missing, "missing bundle");
    Check(std::filesystem::create_directory(bundle), "fixture bundle");
    Await([&] { return client->State() == VirtualMicrophoneState::ready; }, "installed bundle");
    Benchmark(*client);
    Await([&] { return client->State() == VirtualMicrophoneState::failed; }, "missing server");
    client->Close();  // A1 releases a failed lease while the client continues
                      // its one-second retry.
    Input input;
    Log log("ipc-test", true);
    Server server(input, log, socket, TestPeer);
    server.start();
    Await([&] { return client->State() == VirtualMicrophoneState::ready; },
          "retry after failed lease");
    ExerciseRing(input, socket.c_str());
    Benchmark(*client);
    std::array<int16_t, 480> block;
    block.fill(16384);
    std::array<float, 480> output{};
    auto render = [&] { input.render(output.data(), output.size(), mach_absolute_time()); };
    auto feeding = Clock::now();
    // Keep the lease playing beyond 500 ms to exercise the background
    // heartbeat.
    int liveBlocks = 0;
    while (Clock::now() - feeding < 800ms) {
      client->Write(block.data(), block.size());
      std::this_thread::sleep_for(10ms);
      render();
      if (Clock::now() - feeding > 550ms && output.back() == .5f) ++liveBlocks;
    }
    Check(liveBlocks > 5, "client jitter buffer, paced writer and heartbeat");
    client->Close();
    Await(
        [&] {
          render();
          return std::all_of(output.begin(), output.end(), [](float x) { return x == 0; });
        },
        "closed lease returns to silence");
    client->Open();
    std::this_thread::sleep_for(50ms);
    render();
    Check(std::all_of(output.begin(), output.end(), [](float x) { return x == 0; }),
          "new lease is empty");
    client->Close();
  }
  std::cout << "microphone IPC PASS\n";
  return 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
