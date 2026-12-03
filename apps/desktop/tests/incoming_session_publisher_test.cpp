#include "runtime/incoming_session_publisher.h"

#include <libproc.h>
#include <nlohmann/json.hpp>
#include <sys/acl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <uuid/uuid.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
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
void WaitFor(Predicate ready, const char* message) {
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (!ready()) {
    Check(std::chrono::steady_clock::now() < deadline, message);
    std::this_thread::sleep_for(5ms);
  }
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
  std::atomic<unsigned> warnings{0};
  crossdesk::IncomingSessionPublisher publisher;
  auto warn = [&](const std::string& message) {
    std::cerr << "WARN " << message << '\n';
    ++warnings;
  };
  publisher.Start(warn, directory);
  auto initial = WaitForRevision(path, 1);
  for (const char* key : {"version", "pid", "process_start_time_us", "revision", "updated_at_ms"})
    Check(initial.at(key).is_number_integer(), "expected integer metadata");
  Check(initial.size() == 6 && initial.at("controllers") == json::array() &&
        initial.at("version") == 1 && initial.at("pid") == getpid() && initial.at("updated_at_ms") > 0,
        "invalid startup document");
  struct proc_bsdinfo info{};
  Check(proc_pidinfo(getpid(), PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info) &&
        initial.at("process_start_time_us") == info.pbi_start_tvsec * 1000000 + info.pbi_start_tvusec,
        "process start time mismatch");
  Check(PrivateMode(directory, S_IFDIR | 0700) && PrivateMode(path, S_IFREG | 0600),
        "unexpected owner, type or permissions");

  crossdesk::IncomingSessionState::HostNames names;
  uint64_t revision = 1;
  auto publish = [&] {
    publisher.Submit(sessions.Snapshot(names));
    return WaitForRevision(path, ++revision);
  };
  sessions.SetConnected("z", true, names);
  const auto one = publish().at("controllers").at(0);
  Check(one.size() == 4 && one.at("host_name").is_null() && one.at("remote_id") == "z" &&
        one.at("connection_seq").is_number_integer() && one.at("connection_seq") == 1 &&
        one.at("connected_at_ms").is_number_integer() && one.at("connected_at_ms") > 0,
        "unreported name or first sequence");
  names["z"] = " \t\r\n\f\v";
  Check(publish().at("controllers").at(0).at("host_name").is_null(), "blank name");
  names["z"] = "  lumedexuniji.local\n";
  sessions.SetConnected("z", true, names);
  sessions.SetConnected("a", true, names);
  const auto two = publish().at("controllers");
  Check(two.is_array() && two.size() == 2 && two.at(0).at("remote_id") == "a" &&
        two.at(0).at("host_name").is_null() && two.at(0).at("connection_seq") == 2 &&
        two.at(1).at("remote_id") == "z" && two.at(1).at("host_name") == "lumedexuniji.local" &&
        two.at(1).at("connected_at_ms") == one.at("connected_at_ms") &&
        two.at(1).at("connection_seq") == 1, "sorted mixed snapshot or duplicate Connected");
  if (sample) fs::copy_file(path, sample, fs::copy_options::overwrite_existing);
  std::cout << "sample " << std::ifstream(path).rdbuf() << '\n';

  sessions.SetConnected("z", false, names);
  sessions.SetConnected("z", true, names);
  const auto again = publish().at("controllers").at(1);
  Check(again.at("connection_seq") == 3 && again.at("host_name").is_null(),
        "reconnected controller inherited previous name");
  sessions.SetConnected("z", false, names);
  names["z"] = "新主机";
  sessions.SetConnected("z", false, names);
  sessions.SetConnected("z", true, names);
  Check(publish().at("controllers").at(1).at("host_name") == "新主机", "early name was lost");
  auto late = sessions.Snapshot(names);
  sessions.SetConnected("z", false, names);
  sessions.SetConnected("a", false, names);
  publisher.Submit(sessions.Snapshot(names));
  publisher.Submit(std::move(late));
  Check(WaitForRevision(path, ++revision).at("controllers") == json::array(),
        "disconnect or out-of-order submission did not publish []");

  names["q"] = std::string(65536, 'q');
  sessions.SetConnected("q", true, names);
  publisher.Submit(sessions.Snapshot(names));
  WaitFor([&] { return warnings.load() == 1 && !fs::exists(path); }, "oversize stale file");
  names["q"] = "recovered";
  publish();
  DenyNewFiles(directory);
  publisher.Submit(sessions.Snapshot(names));
  WaitFor([&] { return warnings.load() == 2 && !fs::exists(path); }, "unwritable stale file");
  acl_t empty = acl_init(0);
  Check(empty && acl_set_file(directory.c_str(), ACL_TYPE_EXTENDED, empty) == 0, "restore fixture ACL");
  acl_free(empty);
  publish();
  publisher.Stop();
  Check(!fs::exists(path), "normal shutdown left a file");
}

void TestInvalidHostName(const fs::path& directory) {
  const auto path = directory / "incoming-controllers.json";
  std::atomic<bool> warned{false};
  crossdesk::IncomingSessionPublisher publisher;
  publisher.Start([&](const std::string& message) {
    std::cerr << "WARN " << message << '\n';
    warned = message.find("invalid UTF-8") != std::string::npos;
  }, directory);
  WaitForRevision(path, 1);
  crossdesk::IncomingSessionState sessions;
  crossdesk::IncomingSessionState::HostNames names{{"a", "old-name"}};
  sessions.SetConnected("a", true, names);
  publisher.Submit(sessions.Snapshot(names));
  Check(WaitForRevision(path, 2).at("controllers").at(0).at("host_name") == "old-name",
        "missing previous host name");
  names["a"] = "device-\xff";
  publisher.Submit(sessions.Snapshot(names));
  WaitFor([&] { return warned.load() && !fs::exists(path); }, "invalid UTF-8 left a stale file or no warning");
  names["a"] = "valid-again";
  publisher.Submit(sessions.Snapshot(names));
  Check(WaitForRevision(path, 3).at("controllers").at(0).at("host_name") == "valid-again",
        "publisher did not recover after invalid UTF-8");
}

void TestCoalescing(const fs::path& directory) {
  const auto path = directory / "incoming-controllers.json";
  std::promise<void> paused, release;
  auto resume = release.get_future();
  crossdesk::IncomingSessionPublisher publisher;
  publisher.Start([&](const std::string&) {
    paused.set_value();
    resume.wait_for(3s);
  }, directory);
  WaitForRevision(path, 1);

  crossdesk::IncomingSessionState sessions;
  crossdesk::IncomingSessionState::HostNames names{{"a", std::string(65536, 'a')}};
  sessions.SetConnected("a", true, names);
  publisher.Submit(sessions.Snapshot(names));
  Check(paused.get_future().wait_for(3s) == std::future_status::ready, "writer did not pause");
  for (int i = 0; i < 10; ++i) {
    names["a"] = std::to_string(i);
    publisher.Submit(sessions.Snapshot(names));
  }
  auto delayed = sessions.Snapshot(names);
  names["a"] = "latest";
  publisher.Submit(sessions.Snapshot(names));
  publisher.Submit(std::move(delayed));
  release.set_value();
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
  try {
    TestSessionChanges(pattern, argc == 2 ? argv[1] : nullptr);
    TestInvalidHostName(fs::path(pattern) / "invalid-utf8");
    TestCoalescing(fs::path(pattern) / "coalescing");
    TestHomePath(fs::path(pattern) / "home");
    std::cout << "incoming_session_publisher_test: 4/4 passed\n";
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    result = 1;
  }
  fs::remove_all(pattern);
  return result;
}
