#include "microphone_server.h"

#include <SystemConfiguration/SystemConfiguration.h>
#include <bsm/libbsm.h>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <sys/stat.h>

#include <chrono>
#include <filesystem>
#include <memory>

namespace crossdesk::microphone {
namespace {
using namespace std::chrono_literals;
// Receive exactly one descriptor. Close even the delivered subset of a
// truncated message.
int receiveFd(int peer, const Log& log) {
  char version = 0;
  iovec iov{&version, 1};
  alignas(cmsghdr) char ancillary[CMSG_SPACE(4 * sizeof(int))]{};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = ancillary;
  msg.msg_controllen = sizeof(ancillary);
  ssize_t size;
  do {
    size = recvmsg(peer, &msg, 0);
  } while (size < 0 && errno == EINTR);
  if (!log.posix("recvmsg", size < 0 ? errno : (size == 0 ? ECONNRESET : 0))) return -1;

  Fd first;
  unsigned count = 0;
  for (auto c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0))
      continue;
    const size_t bytes = c->cmsg_len - CMSG_LEN(0);
    for (size_t i = 0; i + sizeof(int) <= bytes; i += sizeof(int)) {
      int fd;
      std::memcpy(&fd, CMSG_DATA(c) + i, sizeof(fd));
      if (++count == 1)
        first.value = fd;
      else
        close(fd);
    }
  }
  bool valid = version == protocolVersion && count == 1 && !(msg.msg_flags & MSG_CTRUNC);
  if (!log.posix("SCM_RIGHTS header", valid ? 0 : EPROTO)) return -1;
  return first.release();
}

bool bindSocket(int fd, const char* path, const Log& log) {
  sockaddr_un addr{};
  if (!socketAddress(path, addr)) return log.posix("socket path", ENAMETOOLONG);
  const auto sa = reinterpret_cast<const sockaddr*>(&addr);
  if (bind(fd, sa, addr.sun_len) == 0) return log.posix("bind", 0);
  int error = errno;
  log.posix("bind", error);
  if (error != EADDRINUSE) return false;

  // A killed audio daemon can leave a pathname. Never unlink a live listener or
  // a regular file.
  struct stat st{};
  if (!log.posix("lstat existing socket", lstat(path, &st) < 0 ? errno : 0)) return false;
  if (!log.posix("existing socket type/owner",
                 S_ISSOCK(st.st_mode) && st.st_uid == geteuid() ? 0 : EPERM))
    return false;
  Fd probe(socket(AF_UNIX, SOCK_STREAM, 0));
  if (!log.posix("stale probe socket", probe.value < 0 ? errno : 0)) return false;
  int rc = connect(probe.value, sa, addr.sun_len);
  error = rc < 0 ? errno : 0;
  log.posix("probe existing listener", error);
  if (error != ECONNREFUSED) return false;
  if (!log.posix("unlink stale socket", unlink(path) < 0 ? errno : 0)) return false;
  return log.posix("bind after stale socket", bind(fd, sa, addr.sun_len) < 0 ? errno : 0);
}

std::unique_ptr<Mapping> receiveMapping(int peer, const Log& log) {
  Fd fd(receiveFd(peer, log));
  if (fd.value < 0) return nullptr;
  struct stat st{};
  if (!log.posix("fstat shm", fstat(fd.value, &st) < 0 ? errno : 0)) return nullptr;
  // Darwin can report the size rounded up to a page.
  if (!log.posix("shm size", st.st_size >= static_cast<off_t>(sizeof(Ring)) ? 0 : EINVAL))
    return nullptr;
  // A vnode can shrink after fstat and fault the host when ReadInput touches
  // it. Darwin pshm stat may contain just permission bits. Disambiguate a
  // reported file type against the kernel's descriptor information before
  // accessing it.
  if ((st.st_mode & S_IFMT) != 0) {
    pshm_fdinfo info{};
    errno = 0;
    int size = proc_pidfdinfo(getpid(), fd.value, PROC_PIDFDPSHMINFO, &info, sizeof(info));
    int error = size <= 0 && errno ? errno : EPROTO;
    if (!log.posix("received fd is POSIX shm", size == sizeof(info) ? 0 : error)) return nullptr;
  }
  auto mapping = std::make_unique<Mapping>(fd.value);
  if (!log.posix("driver mmap", mapping->base == MAP_FAILED ? errno : 0)) return nullptr;

  return mapping;
}

}  // namespace

bool checkPeerPath(const std::string& path, const Log& log,
                   int (*readStat)(const char*, struct stat*)) {
  const std::filesystem::path file(path);
  const auto macos = file.parent_path();
  const auto contents = macos.parent_path();
  const auto app = contents.parent_path();
  const bool matches = file.is_absolute() && file.lexically_normal() == file &&
      file.filename() == "CrossDesk" && macos.filename() == "MacOS" &&
      contents.filename() == "Contents" && app.extension() == ".app";
  os_log(log.handle, "peer path shape match=%{public}d path=%{public}s", matches, path.c_str());
  if (!matches) return false;

  for (const auto* level : {&file, &macos, &contents, &app}) {
    struct stat st{};
    if (readStat(level->c_str(), &st) != 0) {
      const int error = errno;
      os_log_error(log.handle, "peer lstat failed path=%{public}s errno=%{public}d", level->c_str(), error);
      return false;
    }
    const bool type_ok = level == &file ? S_ISREG(st.st_mode) : S_ISDIR(st.st_mode);
    const bool trusted = type_ok && st.st_uid == 0 && (st.st_mode & 022) == 0;
    os_log(log.handle, "peer lstat path=%{public}s uid=%{public}u mode=%{public}o trusted=%{public}d",
           level->c_str(), st.st_uid, static_cast<unsigned>(st.st_mode), trusted);
    if (!trusted) return false;
  }
  return true;
}

bool Server::checkPeer(int peer, const Log& log) {
  uid_t uid, consoleUID;
  gid_t gid, consoleGID;
  if (!log.posix("getpeereid", getpeereid(peer, &uid, &gid) < 0 ? errno : 0)) return false;
  os_log(log.handle, "peer uid=%{public}u gid=%{public}u", uid, gid);
  CFStringRef user = SCDynamicStoreCopyConsoleUser(nullptr, &consoleUID, &consoleGID);
  if (user) {
    CFRelease(user);
    os_log(log.handle, "console uid=%{public}u", consoleUID);
    if (!log.posix("console uid", uid == consoleUID ? 0 : EACCES)) return false;
  } else {
    os_log(log.handle, "console user unavailable, requiring peer uid >= 500");
    if (!log.posix("peer uid fallback", uid >= 500 ? 0 : EACCES)) return false;
  }

  audit_token_t token{};
  socklen_t size = sizeof(token);
  if (!log.posix("LOCAL_PEERTOKEN", getsockopt(peer, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &size) < 0
                                        ? errno
                                    : size == sizeof(token) ? 0
                                                            : EPROTO))
    return false;
  const pid_t pid = audit_token_to_pid(token);
  const int version = audit_token_to_pidversion(token);
  os_log(log.handle, "peer audit pid=%{public}d pidversion=%{public}d", pid, version);
  // This variant of proc_pidpath asks the kernel to match the live pidversion
  // against the socket token. Reading the socket token twice would return the
  // same cached identity even after PID reuse.
  char path[PROC_PIDPATHINFO_MAXSIZE]{};
  if (proc_pidpath_audittoken(&token, path, sizeof(path)) <= 0) {
    const int error = errno;
    os_log_error(log.handle, "peer proc_pidpath_audittoken failed pid=%{public}d version=%{public}d errno=%{public}d",
                 pid, version, error);
    return false;
  }
  if (!checkPeerPath(path, log)) return false;

  char after[PROC_PIDPATHINFO_MAXSIZE]{};
  if (proc_pidpath_audittoken(&token, after, sizeof(after)) <= 0) {
    const int error = errno;
    os_log_error(log.handle, "peer pidversion recheck failed pid=%{public}d expected=%{public}d errno=%{public}d",
                 pid, version, error);
    return false;
  }
  const bool same = strcmp(path, after) == 0;
  os_log(log.handle, "peer pidversion confirmed pid=%{public}d version=%{public}d path_unchanged=%{public}d",
         pid, version, same);
  return same;
}

Input::Input() {
  mach_timebase_info_data_t tb{};
  timeoutTicks_ =
      mach_timebase_info(&tb) == KERN_SUCCESS && tb.numer ? 500000000ull * tb.denom / tb.numer : 0;
}

void Input::setRing(Ring* ring) {
  // Sequential consistency orders reader entry, unpublication and reclamation.
  if (active_.exchange(nullptr)) {
    while (readers_.load()) std::this_thread::sleep_for(1ms);
  }
  active_.store(ring);
}

void Input::render(float* out, uint32_t count, uint64_t now) noexcept {
  uint32_t copied = 0;
  const auto previousReaders = readers_.fetch_add(1);
  Ring* ring = active_.load();
  if (ring && previousReaders == 0) {
    const auto beat = ring->heartbeat.load(std::memory_order_acquire);
    const auto read = std::max(ring->read.load(std::memory_order_relaxed),
                               ring->discardBefore.load(std::memory_order_acquire));
    const auto write = ring->write.load(std::memory_order_acquire);
    const auto available = write - read;
    const auto age = now >= beat ? now - beat : beat - now;
    if (!beat || !now || age >= timeoutTicks_) {
      ring->read.store(write, std::memory_order_release);
    } else if (available <= capacity) {
      copied = static_cast<uint32_t>(std::min<uint64_t>(count, available));
      const auto offset = read % capacity;
      const auto first = std::min<size_t>(copied, capacity - offset);
      memcpy(out, ring->pcm + offset, first * sizeof(float));
      memcpy(out + first, ring->pcm, (copied - first) * sizeof(float));
      ring->read.store(read + copied, std::memory_order_release);
      underrunFrames_.fetch_add(count - copied, std::memory_order_relaxed);
    }
  }
  readers_.fetch_sub(1);
  std::fill_n(out + copied, count - copied, 0.f);
  pcmFrames_.fetch_add(copied, std::memory_order_relaxed);
  silentFrames_.fetch_add(count - copied, std::memory_order_relaxed);
}

Server::~Server() {
  stopping_.store(true);
  if (worker_.joinable()) worker_.join();
}

void Server::start() {
  if (worker_.joinable()) return;
  try {
    worker_ = std::thread(&Server::run, this);
  } catch (const std::system_error& e) {
    log_.posix("IPC worker", e.code().value());
  }
}

void Server::run() {
  using Clock = std::chrono::steady_clock;
  Fd listener(socket(AF_UNIX, SOCK_STREAM, 0));
  if (!log_.posix("socket", listener.value < 0 ? errno : 0) ||
      !bindSocket(listener.value, path_.c_str(), log_))
    return;
  if (!log_.posix("chmod", chmod(path_.c_str(), 0666) < 0 ? errno : 0) ||
      !log_.posix("listen", listen(listener.value, 8) < 0 ? errno : 0)) {
    unlink(path_.c_str());
    return;
  }

  Fd active, pending;
  std::unique_ptr<Mapping> mapping;
  auto report = Clock::now() + 5s;
  Clock::time_point deadline{};
  while (!stopping_.load()) {
    pollfd fds[] = {
        {active.value, POLLIN, 0}, {pending.value, POLLIN, 0}, {listener.value, POLLIN, 0}};
    if (poll(fds, 3, 50) < 0) {
      if (errno == EINTR) continue;
      log_.posix("poll", errno);
      break;
    }
    if (fds[0].revents) {
      input_.setRing(nullptr);
      mapping.reset();
      active.reset();
    }
    if (fds[1].revents) {
      auto next = receiveMapping(pending.value, log_);
      if (next) {
        auto* ring = static_cast<Ring*>(next->base);
        // A zero initial heartbeat requests only a health check (same fd and
        // mapping validation). An idle retry must not evict a live stream.
        const bool stream = ring->heartbeat.load(std::memory_order_acquire) != 0;
        if (stream) input_.setRing(ring);
        ssize_t sent;
        do {
          sent = send(pending.value, &mapReady, 1, 0);
        } while (sent < 0 && errno == EINTR);
        if (log_.posix("handshake ACK", sent == 1 ? 0 : sent < 0 ? errno : EIO)) {
          if (stream) {
            mapping = std::move(next);
            active.reset(pending.release());
          }
        } else if (stream) {
          input_.setRing(mapping ? static_cast<Ring*>(mapping->base) : nullptr);
        }
      }
      pending.reset();
    }
    if (pending.value >= 0 && Clock::now() >= deadline) pending.reset();
    if (fds[2].revents & POLLIN) {
      Fd peer(accept(listener.value, nullptr, nullptr));
      int yes = 1;
      if (peer.value >= 0 && check_(peer.value, log_) &&
          log_.posix("SO_NOSIGPIPE",
                     setsockopt(peer.value, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)) < 0 ? errno
                                                                                             : 0) &&
          log_.posix("nonblocking handshake",
                     fcntl(peer.value, F_SETFL, O_NONBLOCK) < 0 ? errno : 0)) {
        pending.reset(peer.release());
        deadline = Clock::now() + 1s;
      }
    }
    if (Clock::now() >= report) {
      const auto pcm = input_.pcmFrames_.exchange(0);
      const auto silent = input_.silentFrames_.exchange(0);
      const auto underrun = input_.underrunFrames_.exchange(0);
      // Idle reads are silence by design; only report windows that carried audio.
      if (pcm || underrun)
        os_log(log_.handle,
               "ReadInput pcm_frames=%{public}llu silence_frames=%{public}llu "
               "underrun_frames=%{public}llu",
               pcm, silent, underrun);
      report = Clock::now() + 5s;
    }
  }
  input_.setRing(nullptr);
  unlink(path_.c_str());
}
}  // namespace crossdesk::microphone
