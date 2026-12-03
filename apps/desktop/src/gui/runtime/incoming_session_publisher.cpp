#include "incoming_session_publisher.h"

#ifdef __APPLE__
#include <fcntl.h>
#include <libproc.h>
#include <nlohmann/json.hpp>
#include <pwd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <optional>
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

std::string Encode(const IncomingSessionSnapshot& snapshot, uint64_t revision, int64_t uptime_ms) {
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
      {"revision", revision}, {"updated_at_ms", WallTimeMs()}, {"updated_uptime_ms", uptime_ms},
      {"controllers", std::move(controllers)}};
  auto bytes = document.dump();
  if (bytes.size() > kMaxBytes) throw std::runtime_error("Controller snapshot exceeds 65536 bytes");
  return bytes;
}

struct FileDescriptor {
  explicit FileDescriptor(int value) : fd(value) {}
  ~FileDescriptor() { if (fd >= 0) close(fd); }
  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;
  int fd;
};

// Pin the directory for temporary creation, rename and cleanup. EnsureDirectory
// may have rejected a symlink or a directory owned by a different user.
int OpenDirectory(const std::filesystem::path& directory) {
  const int fd = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  struct stat info{};
  if (fstat(fd, &info) == 0) {
    if (info.st_uid == getuid()) return fd;
    errno = EPERM;
  }
  const int error = errno;
  close(fd);
  errno = error;
  return -1;
}

int RemoveFile(const std::filesystem::path& directory) {
  FileDescriptor dir(OpenDirectory(directory));
  if (dir.fd < 0 || unlinkat(dir.fd, kFileName, 0) != 0)
    return errno == ENOENT ? 0 : errno;
  return 0;
}

class TemporaryFile {
 public:
  explicit TemporaryFile(int directory) : directory_(directory), file_(-1) {
    uuid_t random;
    uuid_generate_random(random);
    char suffix[37];
    uuid_unparse_lower(random, suffix);
    name_ = std::string(".incoming-") + suffix;
    file_.fd = openat(directory_, name_.c_str(),
                      O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (file_.fd < 0) throw std::system_error(errno, std::generic_category(), "Cannot create temporary session file");
  }

  ~TemporaryFile() { if (!name_.empty()) unlinkat(directory_, name_.c_str(), 0); }

  void Write(const std::string& bytes) {
    if (fchmod(file_.fd, 0600) != 0)
      throw std::system_error(errno, std::generic_category(), "Cannot protect temporary session file");
    size_t offset = 0;
    while (offset < bytes.size()) {
      const auto count = write(file_.fd, bytes.data() + offset, bytes.size() - offset);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0)
        throw std::system_error(count < 0 ? errno : EIO, std::generic_category(), "Cannot write session file");
      offset += static_cast<size_t>(count);
    }
    if (close(std::exchange(file_.fd, -1)) != 0)
      throw std::system_error(errno, std::generic_category(), "Cannot close session file");
  }

  void Commit() {
    if (renameat(directory_, name_.c_str(), directory_, kFileName) != 0)
      throw std::system_error(errno, std::generic_category(), "Cannot replace session file");
    name_.clear();
  }

 private:
  int directory_;
  FileDescriptor file_;
  std::string name_;
};
}  // namespace

void IncomingSessionState::ReportHostName(const std::string& id, const std::string& name) {
  // Cloud host_info has a stable device ID but no transport generation. A late
  // report after Closed looks just like early info from a rejoin. We accept
  // the previous name if that same device was renamed between connections.
  // LAN sessions have independent handlers and random per-session keys.
  connections_[id].host_name = name;
}

void IncomingSessionState::SetConnected(const std::string& id, bool connected) {
  if (connected) {
    auto& connection = connections_[id];
    if (!connection.seq) {
      connection.seq = next_seq_++;
      connection.connected_at_ms = WallTimeMs();
    }
  } else {
    const auto it = connections_.find(id);
    if (it != connections_.end() && it->second.seq) connections_.erase(it);
  }
}

void IncomingSessionState::Disconnected(const std::string& id) {
  connections_.erase(id);  // Also discard early reports for a negotiation that never connected.
}

IncomingSessionSnapshot IncomingSessionState::Snapshot() {
  IncomingSessionSnapshot snapshot;
  snapshot.generation = ++generation_;
  snapshot.controllers.reserve(connections_.size());
  for (const auto& [id, connection] : connections_) {
    if (connection.seq)
      snapshot.controllers.push_back({id, connection.seq, connection.connected_at_ms, connection.host_name});
  }
  return snapshot;
}

struct IncomingSessionPublisher::Worker {
  Worker(std::filesystem::path directory, Warning warn, Options options)
      : directory(std::move(directory)), warn(std::move(warn)), options(std::move(options)) {}

  const std::filesystem::path directory;
  const Warning warn;
  const Options options;

  std::mutex mutex;
  std::condition_variable wake;
  std::optional<IncomingSessionSnapshot> pending;
  std::atomic<uint64_t> latest_generation{0};
  std::atomic<bool> stopping{false};
  bool finished = false;
  bool cleaned = false;
  // Only the writer and shutdown cleanup use this lock. Submit never waits
  // for a filesystem operation, including a rename already in the kernel.
  std::mutex commit_mutex;
  std::once_flag cleanup_once;

  void Cleanup() {
    std::call_once(cleanup_once, [&] {
      int error;
      {
        std::lock_guard commit(commit_mutex);
        error = RemoveFile(directory);
      }
      if (error) warn("Cannot remove incoming session file: " + std::generic_category().message(error));
      {
        std::lock_guard lock(mutex);
        cleaned = true;
      }
      wake.notify_all();
    });
  }

  enum class Result { published, superseded, failed };

  Result Write(const IncomingSessionSnapshot& snapshot, uint64_t revision) {
    try {
      private_file::EnsureDirectory(directory);
      FileDescriptor dir(OpenDirectory(directory));
      if (dir.fd < 0) throw std::system_error(errno, std::generic_category(), "Cannot open session directory");
      TemporaryFile temporary(dir.fd);
      const int64_t uptime = options.uptime_ms ? options.uptime_ms()
          : static_cast<int64_t>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000);
      temporary.Write(Encode(snapshot, revision, uptime));
      if (options.before_commit) options.before_commit(snapshot.generation);
      std::lock_guard commit(commit_mutex);
      // The mandatory startup [] precedes all controller publications. A
      // Submit after this final check is processed immediately after rename.
      if (stopping || (snapshot.generation && snapshot.generation != latest_generation))
        return Result::superseded;
      temporary.Commit();
      return Result::published;
    } catch (const std::exception& e) {
      int error;
      {
        std::lock_guard commit(commit_mutex);
        if (stopping) return Result::superseded;
        error = RemoveFile(directory);
      }
      if (error) warn("Cannot remove incoming session file: " + std::generic_category().message(error));
      warn("Cannot publish incoming sessions: " + std::string(e.what()));
      return Result::failed;
    }
  }

  void Run() {
    IncomingSessionSnapshot current;
    uint64_t revision = 1;
    while (!stopping) {
      const auto start = std::chrono::steady_clock::now();
      const auto result = Write(current, revision);
      if (result == Result::published) ++revision;
      std::unique_lock lock(mutex);
      auto changed = [&] { return stopping || pending.has_value(); };
      if (result == Result::failed || !current.controllers.empty()) {
        const auto interval = result == Result::failed ? options.retry : options.renewal;
        wake.wait_until(lock, start + interval, changed);
      } else {
        wake.wait(lock, changed);
      }
      if (pending) {
        current = std::move(*pending);
        pending.reset();
      }
    }
    Cleanup();
    {
      std::lock_guard lock(mutex);
      finished = true;
    }
    wake.notify_all();
  }
};

void IncomingSessionPublisher::Start(Warning warn, std::filesystem::path directory) {
  Start(std::move(warn), std::move(directory), {});
}

void IncomingSessionPublisher::Start(Warning warn, std::filesystem::path directory, Options options) {
  try {
    if (directory.empty()) directory = CacheDirectory();
    worker_ = std::make_shared<Worker>(directory, warn, std::move(options));
    writer_ = std::thread([worker = worker_] { worker->Run(); });
  } catch (const std::exception& e) {
    if (!directory.empty()) {
      if (int error = RemoveFile(directory))
        warn("Cannot remove incoming session file: " + std::generic_category().message(error));
    }
    warn("Cannot start incoming session publisher: " + std::string(e.what()));
  }
}

void IncomingSessionPublisher::Submit(IncomingSessionSnapshot snapshot) {
  if (!worker_) return;
  {
    std::lock_guard lock(worker_->mutex);
    if (worker_->stopping || snapshot.generation <= worker_->latest_generation) return;
    worker_->pending = std::move(snapshot);
    worker_->latest_generation = worker_->pending->generation;
  }
  worker_->wake.notify_one();
}

void IncomingSessionPublisher::Stop() {
  if (!writer_.joinable()) return;
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 200ms;
  auto worker = worker_;
  std::unique_lock lock(worker->mutex);
  worker->stopping = true;
  worker->wake.notify_all();
  if (!worker->wake.wait_for(lock, 30ms, [&] { return worker->finished; })) {
    // A stalled temporary write cannot publish after cancellation. Remove the
    // visible file independently; serialize with a rename that already began.
    // Both workers own their state and share one cleanup, so a late return
    // cannot remove a subsequent publisher's file a second time.
    try {
      std::thread([worker] { worker->Cleanup(); }).detach();
    } catch (const std::system_error&) {
      // The original writer still performs cleanup on exit.
    }
    worker->wake.wait_until(lock, deadline, [&] { return worker->cleaned; });
  }
  const bool finished = worker->finished;
  lock.unlock();
  if (finished) writer_.join();
  else writer_.detach();
}

}  // namespace crossdesk
#else
namespace crossdesk {
void IncomingSessionState::ReportHostName(const std::string&, const std::string&) {}
void IncomingSessionState::SetConnected(const std::string&, bool) {}
void IncomingSessionState::Disconnected(const std::string&) {}
IncomingSessionSnapshot IncomingSessionState::Snapshot() { return {}; }
void IncomingSessionPublisher::Start(Warning, std::filesystem::path) {}
void IncomingSessionPublisher::Start(Warning, std::filesystem::path, Options) {}
void IncomingSessionPublisher::Submit(IncomingSessionSnapshot) {}
void IncomingSessionPublisher::Stop() {}
}  // namespace crossdesk
#endif

crossdesk::IncomingSessionPublisher::~IncomingSessionPublisher() { Stop(); }
