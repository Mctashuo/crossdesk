#include "incoming_session_publisher.h"

#ifdef __APPLE__
#include <fcntl.h>
#include <libproc.h>
#include <nlohmann/json.hpp>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "private_file.h"

namespace crossdesk {
namespace {
using nlohmann::json;
constexpr char kFileName[] = "incoming-controllers.json";
constexpr size_t kMaxBytes = 65536;

int64_t WallTimeMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::filesystem::path CacheDirectory() {
  const char* home = std::getenv("HOME");
  if (!home || !*home) {
    const auto* user = getpwuid(getuid());
    home = user ? user->pw_dir : nullptr;
  }
  if (!home || !*home) throw std::runtime_error("Cannot resolve home directory");
  return std::filesystem::path(home) / "Library" / "Caches" / "CrossDesk";
}

json HostName(const std::string& value) {
  constexpr char whitespace[] = " \t\n\r\f\v";
  const auto first = value.find_first_not_of(whitespace);
  if (first == std::string::npos) return nullptr;
  const auto last = value.find_last_not_of(whitespace);
  return value.substr(first, last - first + 1);
}

std::string Encode(const IncomingSessionSnapshot& snapshot, uint64_t revision) {
  struct proc_bsdinfo info{};
  const auto pid = getpid();
  if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info))
    throw std::runtime_error("Cannot read process start time");
  auto controllers = json::array();
  for (const auto& entry : snapshot.controllers) {
    controllers.push_back({{"remote_id", entry.remote_id},
                           {"connection_seq", entry.connection_seq},
                           {"connected_at_ms", entry.connected_at_ms},
                           {"host_name", HostName(entry.host_name)}});
  }
  const json document = {{"version", 1}, {"pid", pid},
      {"process_start_time_us", info.pbi_start_tvsec * 1000000 + info.pbi_start_tvusec},
      {"revision", revision}, {"updated_at_ms", WallTimeMs()}, {"controllers", std::move(controllers)}};
  auto bytes = document.dump();
  if (bytes.size() > kMaxBytes) throw std::runtime_error("Controller snapshot exceeds 65536 bytes");
  return bytes;
}
}  // namespace

void IncomingSessionState::SetConnected(const std::string& id, bool connected, HostNames& names) {
  if (!connected) {
    // ICE can re-enter negotiation without a disconnect. Invalidate the old
    // name once, preserving any host info received during the new negotiation.
    if (connected_.erase(id)) names.erase(id);
  } else if (connected_.find(id) == connected_.end()) {
    connected_.emplace(id, Connection{next_seq_++, WallTimeMs()});
  }
}

IncomingSessionSnapshot IncomingSessionState::Snapshot(const HostNames& names) {
  IncomingSessionSnapshot snapshot;
  snapshot.generation = ++generation_;
  snapshot.controllers.reserve(connected_.size());
  for (const auto& [id, connection] : connected_) {
    const auto name = names.find(id);
    snapshot.controllers.push_back({id, connection.seq, connection.connected_at_ms,
                                    name == names.end() ? std::string{} : name->second});
  }
  return snapshot;
}

void IncomingSessionPublisher::Start(Warning warn, std::filesystem::path directory) {
  warn_ = std::move(warn);
  try {
    directory_ = directory.empty() ? CacheDirectory() : std::move(directory);
    writer_ = std::thread(&IncomingSessionPublisher::Run, this);
  } catch (const std::exception& e) {
    if (!directory_.empty()) Remove();
    warn_("Cannot start incoming session publisher: " + std::string(e.what()));
  }
}

void IncomingSessionPublisher::Submit(IncomingSessionSnapshot snapshot) {
  {
    std::lock_guard lock(mutex_);
    // Callbacks release the runtime lock before submitting and can overtake.
    if (stopping_ || snapshot.generation <= latest_generation_) return;
    latest_generation_ = snapshot.generation;
    pending_ = std::move(snapshot);
  }
  wake_.notify_one();
}

void IncomingSessionPublisher::Run() {
  IncomingSessionSnapshot snapshot;  // Always replace a previous process's file with [] first.
  uint64_t revision = 1;
  for (;;) {
    if (Write(snapshot, revision)) ++revision;
    std::unique_lock lock(mutex_);
    wake_.wait(lock, [this] { return stopping_ || pending_.has_value(); });
    if (stopping_) return;
    snapshot = std::move(*pending_);
    pending_.reset();
  }
}

bool IncomingSessionPublisher::Write(const IncomingSessionSnapshot& snapshot, uint64_t revision) {
  try {
    private_file::EnsureDirectory(directory_);
    const auto path = directory_ / kFileName;
    private_file::Write(path, Encode(snapshot, revision));
    // open(..., 0600) also honors the process umask.
    if (fchmodat(AT_FDCWD, path.c_str(), 0600, AT_SYMLINK_NOFOLLOW) != 0)
      throw std::system_error(errno, std::generic_category(), "Cannot protect session file");
    return true;
  } catch (const std::exception& e) {
    Remove();
    warn_("Cannot publish incoming sessions: " + std::string(e.what()));
    return false;
  }
}

void IncomingSessionPublisher::Remove() {
  // EnsureDirectory may have rejected a symlink or a foreign-owned directory.
  // Pin and validate the parent before unlinking anything through it.
  int error = 0;
  const int fd = open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    error = errno;
  } else {
    struct stat info{};
    if (fstat(fd, &info) != 0) error = errno;
    else if (info.st_uid != getuid()) error = EPERM;
    else if (unlinkat(fd, kFileName, 0) != 0) error = errno;
    close(fd);
  }
  if (error && error != ENOENT)
    warn_("Cannot remove incoming session file: " + std::generic_category().message(error));
}

void IncomingSessionPublisher::Stop() {
  if (!writer_.joinable()) return;
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    pending_.reset();
  }
  wake_.notify_one();
  writer_.join();
  Remove();
}

}  // namespace crossdesk
#else
namespace crossdesk {
void IncomingSessionState::SetConnected(const std::string&, bool, HostNames&) {}
IncomingSessionSnapshot IncomingSessionState::Snapshot(const HostNames&) { return {}; }
void IncomingSessionPublisher::Start(Warning, std::filesystem::path) {}
void IncomingSessionPublisher::Submit(IncomingSessionSnapshot) {}
void IncomingSessionPublisher::Stop() {}
}  // namespace crossdesk
#endif

crossdesk::IncomingSessionPublisher::~IncomingSessionPublisher() { Stop(); }
