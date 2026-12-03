#include "runtime/incoming_session_publisher.h"

#include <libproc.h>
#include <nlohmann/json.hpp>
#include <sys/acl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using nlohmann::json;

void Check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

template <typename Predicate>
void WaitFor(Predicate ready, const char* message, std::chrono::milliseconds timeout = 3s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!ready()) {
    Check(std::chrono::steady_clock::now() < deadline, message);
    std::this_thread::sleep_for(5ms);
  }
}

json ReadDocument(const fs::path& path) {
  std::ifstream input(path);
  return input ? json::parse(input, nullptr, false) : json();
}

json WaitForRevision(const fs::path& path, uint64_t revision) {
  json document;
  WaitFor([&] {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    document = json::parse(input, nullptr, false);
    return document.contains("revision") && document.at("revision").is_number_integer() &&
           document.at("revision") == revision;
  }, "timed out waiting for revision");
  return document;
}

bool PrivateMode(const fs::path& path, mode_t mode) {
  struct stat info{};
  return lstat(path.c_str(), &info) == 0 && info.st_uid == getuid() &&
         (info.st_mode & (S_IFMT | 07777)) == mode;
}

// Darwin ACLs can deny creation while still permitting removal of stale data.
void DenyNewFiles(const fs::path& directory) {
  uuid_t everyone;
  acl_t acl = acl_init(1);
  acl_entry_t entry;
  acl_permset_t permissions;
  bool ok = acl && uuid_parse("ABCDEFAB-CDEF-ABCD-EFAB-CDEF0000000C", everyone) == 0 &&
            acl_create_entry(&acl, &entry) == 0 &&
            acl_set_tag_type(entry, ACL_EXTENDED_DENY) == 0 &&
            acl_set_qualifier(entry, everyone) == 0 &&
            acl_get_permset(entry, &permissions) == 0 &&
            acl_add_perm(permissions, ACL_ADD_FILE) == 0 &&
            acl_set_file(directory.c_str(), ACL_TYPE_EXTENDED, acl) == 0;
  if (acl) acl_free(acl);
  Check(ok, "could not deny file creation in fixture directory");
}

void TestSessionChanges(const fs::path& root, const char* sample) {
  const auto directory = root / "CrossDesk";
  const auto path = directory / "incoming-controllers.json";
  fs::create_directory(directory);
  std::ofstream(path) << R"({"stale":true})";
  crossdesk::IncomingSessionState sessions;
  auto warnings = std::make_shared<std::atomic<unsigned>>(0);
  crossdesk::IncomingSessionPublisher publisher;
  auto warn = [warnings](const std::string& message) {
    std::cerr << "WARN " << message << '\n';
    ++*warnings;
  };
  const auto before_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
  publisher.Start(warn, directory);
  auto initial = WaitForRevision(path, 1);
  Check(initial.at("updated_uptime_ms") >= before_start &&
        initial.at("updated_uptime_ms") <= clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000,
        "timestamp is not on the system uptime clock");
  for (const char* key : {"version", "pid", "process_start_time_us", "revision", "updated_at_ms", "updated_uptime_ms"})
    Check(initial.at(key).is_number_integer(), "expected integer metadata");
  Check(initial.size() == 7 && initial.at("controllers") == json::array() &&
        initial.at("version") == 1 && initial.at("pid") == getpid() && initial.at("updated_at_ms") > 0,
        "invalid startup document");
  struct proc_bsdinfo info{};
  Check(proc_pidinfo(getpid(), PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info) &&
        initial.at("process_start_time_us") == info.pbi_start_tvsec * 1000000 + info.pbi_start_tvusec,
        "process start time mismatch");
  Check(PrivateMode(directory, S_IFDIR | 0700) && PrivateMode(path, S_IFREG | 0600),
        "unexpected owner, type or permissions");

  uint64_t revision = 1;
  auto publish = [&] {
    publisher.Submit(sessions.Snapshot());
    return WaitForRevision(path, ++revision);
  };
  sessions.SetConnected("z", true);
  const auto one = publish().at("controllers").at(0);
  Check(one.size() == 4 && one.at("host_name").is_null() && one.at("remote_id") == "z" &&
        one.at("connection_seq").is_number_integer() && one.at("connection_seq") == 1 &&
        one.at("connected_at_ms").is_number_integer() && one.at("connected_at_ms") > 0,
        "unreported name or first sequence");
  sessions.ReportHostName("z", " \t\r\n\f\v");
  Check(publish().at("controllers").at(0).at("host_name").is_null(), "blank name");
  sessions.ReportHostName("z", "  lumedexuniji.local\n");
  sessions.SetConnected("z", true);
  sessions.SetConnected("a", true);
  const auto two = publish().at("controllers");
  Check(two.is_array() && two.size() == 2 && two.at(0).at("remote_id") == "a" &&
        two.at(0).at("host_name").is_null() && two.at(0).at("connection_seq") == 2 &&
        two.at(1).at("remote_id") == "z" && two.at(1).at("host_name") == "lumedexuniji.local" &&
        two.at(1).at("connected_at_ms") == one.at("connected_at_ms") &&
        two.at(1).at("connection_seq") == 1, "sorted mixed snapshot or duplicate Connected");
  if (sample) fs::copy_file(path, sample, fs::copy_options::overwrite_existing);
  std::cout << "sample " << std::ifstream(path).rdbuf() << '\n';

  sessions.SetConnected("z", false);
  sessions.SetConnected("z", true);
  const auto again = publish().at("controllers").at(1);
  Check(again.at("connection_seq") == 3 && again.at("host_name").is_null(),
        "reconnected controller inherited previous name");
  sessions.SetConnected("z", false);
  sessions.ReportHostName("z", "新主机");
  sessions.SetConnected("z", false);
  sessions.SetConnected("z", true);
  Check(publish().at("controllers").at(1).at("host_name") == "新主机", "early name was lost");
  auto late = sessions.Snapshot();
  sessions.SetConnected("z", false);
  sessions.SetConnected("a", false);
  publisher.Submit(sessions.Snapshot());
  publisher.Submit(std::move(late));
  Check(WaitForRevision(path, ++revision).at("controllers") == json::array(),
        "disconnect or out-of-order submission did not publish []");

  sessions.ReportHostName("q", std::string(65536, 'q'));
  sessions.SetConnected("q", true);
  publisher.Submit(sessions.Snapshot());
  WaitFor([&] { return warnings->load() == 1 && !fs::exists(path); }, "oversize stale file");
  sessions.ReportHostName("q", "recovered");
  publish();
  DenyNewFiles(directory);
  publisher.Submit(sessions.Snapshot());
  WaitFor([&] { return warnings->load() == 2 && !fs::exists(path); }, "unwritable stale file");
  acl_t empty = acl_init(0);
  Check(empty && acl_set_file(directory.c_str(), ACL_TYPE_EXTENDED, empty) == 0, "restore fixture ACL");
  acl_free(empty);
  publish();
  publisher.Stop();
  Check(!fs::exists(path), "normal shutdown left a file");
}

void TestIndependentHostNames() {
  crossdesk::IncomingSessionState sessions;
  std::string ui_name = "first";
  sessions.ReportHostName("a", ui_name);
  ui_name = "ui-only";
  sessions.SetConnected("a", true);
  Check(sessions.Snapshot().controllers.at(0).host_name == "first", "snapshot borrowed UI storage");
  sessions.SetConnected("a", false);
  Check(ui_name == "ui-only", "publisher erased the UI name");
  sessions.SetConnected("a", true);
  Check(sessions.Snapshot().controllers.at(0).host_name.empty(), "ICE restart reused UI name");
  sessions.ReportHostName("b", "early");
  sessions.Disconnected("b");
  sessions.SetConnected("b", true);
  Check(sessions.Snapshot().controllers.at(1).host_name.empty(), "Closed retained an early name");
}

void TestLateOldHostInfoAfterClosed() {
  crossdesk::IncomingSessionState sessions;
  std::mutex status_mutex;
  sessions.SetConnected("cloud-id", true);
  sessions.ReportHostName("cloud-id", "old-host");
  const auto old_seq = sessions.Snapshot().controllers.at(0).connection_seq;
  std::promise<void> entered, resume;
  auto ready = entered.get_future();
  auto go = resume.get_future();
  std::thread old_data([&] {
    const std::string decoded_name = "old-host";
    entered.set_value();
    go.wait();
    std::lock_guard lock(status_mutex);
    sessions.ReportHostName("cloud-id", decoded_name);
  });
  ready.wait();
  {
    std::lock_guard lock(status_mutex);
    sessions.Disconnected("cloud-id");
  }
  resume.set_value();
  old_data.join();
  sessions.SetConnected("cloud-id", true);
  const auto current = sessions.Snapshot().controllers.at(0);
  // Known limitation: a late cloud report has the same stable device ID as
  // an early report from the replacement. Accept the last reported name.
  Check(current.connection_seq == old_seq + 1 && current.host_name == "old-host",
        "accepted cloud callback limitation changed");
}

void TestUptimeAndRenewal(const fs::path& directory) {
  const auto path = directory / "incoming-controllers.json";
  auto uptime = std::make_shared<std::atomic<int64_t>>(123);
  crossdesk::IncomingSessionPublisher::Options options;
  Check(options.renewal == 3s && options.retry == 1s, "unexpected production intervals");
  options.renewal = 35ms;
  options.uptime_ms = [uptime] { return uptime->load(); };
  crossdesk::IncomingSessionPublisher publisher;
  publisher.Start([](const std::string& text) { std::cerr << text << '\n'; }, directory, options);
  Check(WaitForRevision(path, 1).at("updated_uptime_ms") == 123, "wrong startup uptime");
  crossdesk::IncomingSessionState sessions;
  sessions.ReportHostName("a", "same");
  sessions.SetConnected("a", true);
  publisher.Submit(sessions.Snapshot());
  json original;
  WaitFor([&] {
    original = ReadDocument(path);
    return !original.at("controllers").empty();
  }, "missing connected snapshot");
  *uptime = 3123;
  WaitFor([&] {
    auto data = ReadDocument(path);
    return data.at("revision") > original.at("revision") && data.at("updated_uptime_ms") == 3123 &&
           data.at("controllers") == original.at("controllers");
  }, "active snapshot did not renew", 500ms);
  sessions.SetConnected("a", false);
  publisher.Submit(sessions.Snapshot());
  WaitFor([&] { return ReadDocument(path).at("controllers").empty(); }, "missing disconnect");
  const auto empty = ReadDocument(path);
  std::this_thread::sleep_for(3 * options.renewal);
  Check(ReadDocument(path) == empty, "empty snapshot renewed");
}

void TestRetryLatest(const fs::path& directory) {
  const auto path = directory / "incoming-controllers.json";
  auto failures = std::make_shared<std::atomic<int>>(0);
  auto uptime = std::make_shared<std::atomic<int64_t>>(42);
  crossdesk::IncomingSessionPublisher::Options options;
  options.uptime_ms = [uptime] { return uptime->load(); };
  options.retry = 25ms;
  crossdesk::IncomingSessionPublisher publisher;
  publisher.Start([failures](const std::string& message) {
    if (message.find("Cannot publish") != std::string::npos) ++*failures;
  }, directory, options);
  WaitForRevision(path, 1);
  crossdesk::IncomingSessionState sessions;
  sessions.ReportHostName("a", "old");
  sessions.SetConnected("a", true);
  publisher.Submit(sessions.Snapshot());
  const auto old = WaitForRevision(path, 2);
  Check(chflags(path.c_str(), UF_IMMUTABLE) == 0, "lock stale file");
  // Clear the flag even when checking a deliberately broken publisher.
  struct Unlock {
    const fs::path& path;
    ~Unlock() { chflags(path.c_str(), 0); }
  } unlock{path};
  *uptime = 10043;
  sessions.ReportHostName("a", "updated");
  publisher.Submit(sessions.Snapshot());
  WaitFor([&] { return failures->load() > 0; }, "no write failure");
  sessions.SetConnected("a", false);
  publisher.Submit(sessions.Snapshot());
  WaitFor([&] { return failures->load() >= 3; }, "failed empty snapshot never retried", 500ms);
  Check(ReadDocument(path) == old && uptime->load() - old.at("updated_uptime_ms").get<int64_t>() > 10000,
        "locked stale file became fresh");
  Check(chflags(path.c_str(), 0) == 0, "unlock stale file");
  WaitFor([&] {
    auto doc = ReadDocument(path);
    return doc.is_object() && doc.at("controllers").empty() && doc.at("updated_uptime_ms") == uptime->load();
  }, "latest snapshot did not recover without another event", 500ms);
}

struct WritePause {
  std::promise<void> entered, release;
  void Wait() {
    entered.set_value();
    release.get_future().wait_for(2s);
  }
  void WaitForWriter() {
    Check(entered.get_future().wait_for(500ms) == std::future_status::ready, "writer did not pause");
  }
};

void TestSupersededWrite(const fs::path& directory) {
  const auto path = directory / "incoming-controllers.json";
  auto old = std::make_shared<WritePause>(), empty = std::make_shared<WritePause>();
  crossdesk::IncomingSessionPublisher::Options options;
  options.before_commit = [old, empty](uint64_t generation) {
    if (generation == 1) old->Wait();
    if (generation == 2) empty->Wait();
  };
  crossdesk::IncomingSessionPublisher publisher;
  publisher.Start([](const std::string&) {}, directory, options);
  WaitForRevision(path, 1);
  crossdesk::IncomingSessionState sessions;
  sessions.ReportHostName("a", "stale");
  sessions.SetConnected("a", true);
  publisher.Submit(sessions.Snapshot());
  old->WaitForWriter();
  bool staged_privately = false;
  for (const auto& file : fs::directory_iterator(directory)) {
    if (file.path() != path) staged_privately = PrivateMode(file.path(), S_IFREG | 0600);
  }
  sessions.SetConnected("a", false);
  publisher.Submit(sessions.Snapshot());
  old->release.set_value();
  empty->WaitForWriter();
  const auto intermediate = ReadDocument(path);
  empty->release.set_value();
  Check(staged_privately, "snapshot was not staged privately beside the target");
  Check(intermediate.at("revision") == 1 && intermediate.at("controllers").empty(),
        "superseded snapshot reached the target");
  Check(WaitForRevision(path, 2).at("controllers").empty(), "empty replacement missing");
  Check(std::distance(fs::directory_iterator(directory), fs::directory_iterator{}) == 1, "leaked temporary file");
}

void TestStopDuringWrite(const fs::path& directory) {
  const auto path = directory / "incoming-controllers.json";
  auto pause = std::make_shared<WritePause>();
  std::weak_ptr<WritePause> worker_lifetime = pause;
  auto publisher = std::make_unique<crossdesk::IncomingSessionPublisher>();
  {
    crossdesk::IncomingSessionPublisher::Options options;
    options.before_commit = [pause](uint64_t generation) { if (generation == 2) pause->Wait(); };
    publisher->Start([](const std::string&) {}, directory, options);
  }
  WaitForRevision(path, 1);
  crossdesk::IncomingSessionState sessions;
  sessions.ReportHostName("a", "old");
  sessions.SetConnected("a", true);
  publisher->Submit(sessions.Snapshot());
  WaitForRevision(path, 2);
  publisher->Submit(sessions.Snapshot());
  pause->WaitForWriter();
  auto stop = std::async(std::launch::async, [&] { publisher->Stop(); });
  const bool stopped = stop.wait_for(500ms) == std::future_status::ready;
  const bool removed = !fs::exists(path);
  if (stopped && removed) std::ofstream(path) << "next publisher";
  if (stopped) publisher.reset();
  pause->release.set_value();
  stop.get();
  Check(stopped && removed, "Stop waited for a stalled temporary write or left old names");
  pause.reset();
  WaitFor([&] { return worker_lifetime.expired(); }, "stopped writer did not exit");
  Check(std::distance(fs::directory_iterator(directory), fs::directory_iterator{}) == 1,
        "stopped writer did not discard its temporary file");
  std::string next;
  std::getline(std::ifstream(path), next);
  Check(next == "next publisher", "stopped writer touched a replacement file");
}

void TestInvalidHostName(const fs::path& directory) {
  const auto path = directory / "incoming-controllers.json";
  auto warned = std::make_shared<std::atomic<bool>>(false);
  crossdesk::IncomingSessionPublisher publisher;
  publisher.Start([warned](const std::string& message) {
    std::cerr << "WARN " << message << '\n';
    *warned = message.find("invalid UTF-8") != std::string::npos;
  }, directory);
  WaitForRevision(path, 1);
  crossdesk::IncomingSessionState sessions;
  sessions.ReportHostName("a", "old-name");
  sessions.SetConnected("a", true);
  publisher.Submit(sessions.Snapshot());
  Check(WaitForRevision(path, 2).at("controllers").at(0).at("host_name") == "old-name",
        "missing previous host name");
  sessions.ReportHostName("a", "device-\xff");
  publisher.Submit(sessions.Snapshot());
  WaitFor([&] { return warned->load() && !fs::exists(path); }, "invalid UTF-8 left a stale file or no warning");
  sessions.ReportHostName("a", "valid-again");
  publisher.Submit(sessions.Snapshot());
  Check(WaitForRevision(path, 3).at("controllers").at(0).at("host_name") == "valid-again",
        "publisher did not recover after invalid UTF-8");
}

void TestCoalescing(const fs::path& directory) {
  const auto path = directory / "incoming-controllers.json";
  auto pause = std::make_shared<WritePause>();
  crossdesk::IncomingSessionPublisher publisher;
  publisher.Start([pause](const std::string&) { pause->Wait(); }, directory);
  WaitForRevision(path, 1);

  crossdesk::IncomingSessionState sessions;
  sessions.ReportHostName("a", std::string(65536, 'a'));
  sessions.SetConnected("a", true);
  publisher.Submit(sessions.Snapshot());
  pause->WaitForWriter();
  for (int i = 0; i < 10; ++i) {
    sessions.ReportHostName("a", std::to_string(i));
    publisher.Submit(sessions.Snapshot());
  }
  auto delayed = sessions.Snapshot();
  sessions.ReportHostName("a", "latest");
  publisher.Submit(sessions.Snapshot());
  publisher.Submit(std::move(delayed));
  pause->release.set_value();
  Check(WaitForRevision(path, 2).at("controllers").at(0).at("host_name") == "latest",
        "coalesced callbacks lost the latest snapshot or skipped a publication revision");
}

void TestHomePath(const fs::path& root) {
  Check(setenv("HOME", root.c_str(), 1) == 0 &&
        setenv("XDG_CACHE_HOME", (root / "xdg").c_str(), 1) == 0, "set test environment");
  const auto directory = root / "Library" / "Caches" / "CrossDesk";
  const auto path = directory / "incoming-controllers.json";
  fs::create_directories(directory);
  const auto original = root / "original";
  std::ofstream(original) << "original";
  fs::create_symlink(original, path);
  {
    crossdesk::IncomingSessionPublisher publisher;
    publisher.Start([](const std::string& message) { std::cerr << message << '\n'; });
    WaitForRevision(path, 1);
    Check(PrivateMode(path, S_IFREG | 0600), "startup left symlink at HOME cache path");
  }
  std::string contents;
  std::ifstream(original) >> contents;
  Check(contents == "original" && !fs::exists(path) && !fs::exists(root / "xdg"),
        "unexpected cleanup, symlink write or XDG path");
}
}  // namespace

int main(int argc, char** argv) {
  auto pattern = (fs::temp_directory_path() / "incoming-session-XXXXXX").string();
  if (!mkdtemp(pattern.data())) return 1;
  int result = 0;
  int passed = 0;
  int total = 0;
  auto run = [&](const char* name, auto test) {
    ++total;
    try {
      test();
      ++passed;
    } catch (const std::exception& e) {
      std::cerr << name << ": " << e.what() << '\n';
      result = 1;
    }
  };
  run("TestSessionChanges", [&] { TestSessionChanges(pattern, argc == 2 ? argv[1] : nullptr); });
  run("TestInvalidHostName", [&] { TestInvalidHostName(fs::path(pattern) / "invalid-utf8"); });
  run("TestCoalescing", [&] { TestCoalescing(fs::path(pattern) / "coalescing"); });
  run("TestIndependentHostNames", TestIndependentHostNames);
  run("TestLateOldHostInfoAfterClosed", TestLateOldHostInfoAfterClosed);
  run("TestUptimeAndRenewal", [&] { TestUptimeAndRenewal(fs::path(pattern) / "renew"); });
  run("TestRetryLatest", [&] { TestRetryLatest(fs::path(pattern) / "retry"); });
  run("TestSupersededWrite", [&] { TestSupersededWrite(fs::path(pattern) / "superseded"); });
  run("TestStopDuringWrite", [&] { TestStopDuringWrite(fs::path(pattern) / "stop"); });
  run("TestHomePath", [&] { TestHomePath(fs::path(pattern) / "home"); });
  std::cout << "incoming_session_publisher_test: " << passed << "/" << total << " passed\n";
  fs::remove_all(pattern);
  return result;
}
