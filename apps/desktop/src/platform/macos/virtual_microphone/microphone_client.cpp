#include "microphone_client.h"

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <thread>

#include "microphone_jitter_buffer.h"

namespace crossdesk::microphone {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

bool passFd(int peer, int fd) {
  char version = protocolVersion;
  iovec iov{&version, 1};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof(control);
  auto* c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &fd, sizeof(fd));
  ssize_t sent;
  do {
    sent = sendmsg(peer, &msg, 0);
  } while (sent < 0 && errno == EINTR);
  if (sent != 1) return false;
  pollfd ack{peer, POLLIN, 0};
  char result{};
  return poll(&ack, 1, 500) > 0 && recv(peer, &result, 1, 0) == 1 && result == mapReady;
}

bool bundlePresent(const std::string& path) {
  struct stat st{};
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

class Client final : public VirtualMicrophone {
 public:
  Client(const char* socket, const char* bundle)
      : socket_(socket),
        bundle_(bundle),
        present_(bundlePresent(bundle_)),
        worker_(&Client::run, this) {}
  ~Client() override {
    stopping_.store(true);
    dispatch_semaphore_signal(wake_);
    worker_.join();
    dispatch_release(wake_);
  }

  void Reprobe() override {
    present_.store(bundlePresent(bundle_));
    dispatch_semaphore_signal(wake_);
  }

  VirtualMicrophoneState State() const override {
    if (!present_.load()) return VirtualMicrophoneState::driver_missing;
    return failed_.load() ? VirtualMicrophoneState::failed : VirtualMicrophoneState::ready;
  }
  void Open() override {
    if (generation_.load() % 2) return;
    ++generation_;
    dispatch_semaphore_signal(wake_);
  }
  void Write(const int16_t* samples, size_t count) override {
    if (generation_.load() % 2) audio_.Push(samples, count);
  }
  void Close() override {
    if (!(generation_.load() % 2)) return;
    ++generation_;
    audio_.DiscardQueued();
    dispatch_semaphore_signal(wake_);
  }

 private:
  void run() {
    uint64_t generation = 0;
    std::unique_ptr<Connection> connection;
    std::array<float, rate / 100> samples{};
    auto nextCheck = Clock::now() + 1s;
    Clock::time_point nextAttempt{}, nextBlock{}, nextBeat{};
    while (!stopping_.load()) {
      const auto now = Clock::now();
      if (now >= nextCheck) {
        present_.store(bundlePresent(bundle_));
        nextCheck = now + 1s;
      }
      // Even generations are closed. A rapid Close/Open still invalidates the
      // old handshake, mapping and consumer cursor before any new publication.
      const auto requested = generation_.load();
      if (requested != generation) {
        connection.reset();
        generation = requested;
        if (generation % 2) audio_.ResetPlayback();
      }
      const bool open = generation % 2;
      if (!present_.load()) connection.reset();
      if (!connection && present_.load() && (open || failed_.load()) && now >= nextAttempt) {
        auto attempt = std::make_unique<Connection>();
        const bool ok = attempt->connectTo(
            socket_.c_str(), open ? Connection::Mode::stream : Connection::Mode::probe);
        failed_.store(!ok);
        nextAttempt = ok ? Clock::time_point{} : Clock::now() + 1s;
        // After a failure A1 releases the lease. Probe until State can
        // advertise recovery even without another Open; an idle probe sends no
        // audio.
        if (ok && open && generation_.load() == generation) {
          connection = std::move(attempt);
          nextBeat = nextBlock = Clock::now();
        }
      }
      if (connection) {
        const auto tick = Clock::now();
        if (tick >= nextBeat) {
          if (!connection->alive()) {
            connection.reset();
            failed_.store(true);
            nextAttempt = tick + 1s;
            continue;
          }
          connection->ring().heartbeat.store(mach_absolute_time(), std::memory_order_release);
          nextBeat = tick + 100ms;
        }
        if (tick >= nextBlock) {
          audio_.Pull(samples.data(), samples.size());
          if (generation_.load() != generation) continue;
          connection->ring().append(samples.data(), samples.size());
          nextBlock += 10ms;
          if (nextBlock <= tick) nextBlock = tick + 10ms;
        }
      }
      auto until = nextCheck;
      if (connection)
        until = std::min(until, nextBlock);
      else if (present_.load() && (open || failed_.load()))
        until = std::min(until, nextAttempt);
      const auto delay =
          std::chrono::duration_cast<std::chrono::nanoseconds>(until - Clock::now()).count();
      if (delay > 0) dispatch_semaphore_wait(wake_, dispatch_time(DISPATCH_TIME_NOW, delay));
    }
  }

  const std::string socket_, bundle_;
  std::atomic<bool> present_, failed_{false}, stopping_{false};
  // Open/Write/Close are serialized by the host controller; only it advances this counter.
  std::atomic<uint64_t> generation_{0};
  MicrophoneJitterBuffer audio_;
  dispatch_semaphore_t wake_ = dispatch_semaphore_create(0);
  std::thread worker_;
};
}  // namespace

Connection::~Connection() {
  if (mapping_ && mapping_->base != MAP_FAILED)
    ring().heartbeat.store(0, std::memory_order_release);
}

bool Connection::connectTo(const char* path, Mode mode) {
  sockaddr_un addr{};
  if (!socketAddress(path, addr)) return false;
  peer_.reset(socket(AF_UNIX, SOCK_STREAM, 0));
  int yes = 1;
  if (peer_.value < 0 || setsockopt(peer_.value, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)) < 0 ||
      fcntl(peer_.value, F_SETFL, O_NONBLOCK) < 0)
    return false;
  if (connect(peer_.value, reinterpret_cast<const sockaddr*>(&addr), addr.sun_len) < 0) {
    if (errno != EINPROGRESS) return false;
    pollfd wait{peer_.value, POLLOUT, 0};
    int error{};
    socklen_t size = sizeof(error);
    if (poll(&wait, 1, 500) <= 0 ||
        getsockopt(peer_.value, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error)
      return false;
  }

  char name[32];
  snprintf(name, sizeof(name), "/cdmic-%08x%08x", arc4random(), arc4random());
  Fd fd(shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600));
  if (fd.value < 0) return false;
  const bool sized = ftruncate(fd.value, sizeof(Ring)) == 0;
  if (shm_unlink(name) < 0 || !sized) return false;
  auto mapping = std::make_unique<Mapping>(fd.value);
  if (mapping->base == MAP_FAILED) return false;
  auto* ring = new (mapping->base) Ring{};
  if (mode == Mode::stream) ring->heartbeat.store(mach_absolute_time(), std::memory_order_release);
  if (!passFd(peer_.value, fd.value)) return false;
  mapping_ = std::move(mapping);
  return true;
}

bool Connection::alive() const {
  char byte;
  return recv(peer_.value, &byte, 1, MSG_DONTWAIT) < 0 &&
         (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
}

std::unique_ptr<VirtualMicrophone> makeClient(const char* socket, const char* bundle) {
  return std::make_unique<Client>(socket, bundle);
}
}  // namespace crossdesk::microphone

std::unique_ptr<crossdesk::VirtualMicrophone> crossdesk::CreateVirtualMicrophone() {
  return microphone::makeClient(microphone::socketPath, microphone::bundlePath);
}
