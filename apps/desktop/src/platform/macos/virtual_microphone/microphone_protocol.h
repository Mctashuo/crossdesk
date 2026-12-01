#pragma once

#include <CoreAudio/CoreAudioTypes.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include "microphone_paths.h"

namespace crossdesk::microphone {

inline constexpr char deviceName[] = "CrossDesk Microphone";
inline constexpr char deviceUID[] = "cn.crossdesk.microphone.device";
inline constexpr uint32_t rate = 48000;
inline constexpr uint32_t capacity = 16384;
inline constexpr char protocolVersion = 1;
inline constexpr char mapReady = 'R';

inline AudioStreamBasicDescription format() {
  return {rate,
          kAudioFormatLinearPCM,
          kAudioFormatFlagsNativeFloatPacked,
          sizeof(float),
          1,
          sizeof(float),
          1,
          32,
          0};
}

inline bool socketAddress(const char* path, sockaddr_un& addr) {
  const size_t size = strlen(path) + 1;
  if (size > sizeof(addr.sun_path)) return false;
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, path, size);
  addr.sun_len = offsetof(sockaddr_un, sun_path) + size;
  return true;
}

// Version 1, native macOS ABI. The sender constructs the object before sending
// the fd.
struct Ring {
  alignas(64) std::atomic<uint64_t> write{0};
  alignas(64) std::atomic<uint64_t> read{0};
  alignas(64) std::atomic<uint64_t> heartbeat{0};  // mach_absolute_time ticks
  // Occupies padding before pcm. Only the consumer advances read, even after a stall.
  std::atomic<uint64_t> discardBefore{0};
  alignas(64) float pcm[capacity]{};

  size_t append(const float* data, size_t frames) {
    const auto pos = write.load(std::memory_order_relaxed);
    const auto used = pos - read.load(std::memory_order_acquire);
    if (used >= rate / 10) {
      // A recording app stopped pulling. Retire the backlog on its next read.
      discardBefore.store(pos, std::memory_order_release);
      return 0;
    }
    const auto count = std::min<size_t>(frames, capacity - used);
    const auto offset = pos % capacity;
    const auto first = std::min<size_t>(count, capacity - offset);
    memcpy(pcm + offset, data, first * sizeof(float));
    memcpy(pcm, data + first, (count - first) * sizeof(float));
    write.store(pos + count, std::memory_order_release);
    return count;
  }
};
static_assert(offsetof(Ring, pcm) == 192);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<Ring*>::is_always_lock_free);

struct Fd {
  explicit Fd(int fd = -1) : value(fd) {}
  ~Fd() { reset(); }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  void reset(int next = -1) {
    if (value >= 0) close(value);
    value = next;
  }
  int release() { return std::exchange(value, -1); }
  int value;
};

struct Mapping {
  explicit Mapping(int fd)
      : base(mmap(nullptr, sizeof(Ring), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) {}
  ~Mapping() {
    if (base != MAP_FAILED) munmap(base, sizeof(Ring));
  }
  Mapping(const Mapping&) = delete;
  Mapping& operator=(const Mapping&) = delete;
  void* base;
};

struct Log {
  explicit Log(const char* category, bool printErrors = false)
      : handle(os_log_create("cn.crossdesk.microphone", category)), printErrors(printErrors) {}
  ~Log() { os_release(handle); }
  bool result(const char* step, const char* domain, int code) const {
    if (code) os_log_error(handle, "%{public}s %{public}s=%{public}d", step, domain, code);
    if (printErrors && code) std::fprintf(stderr, "%s %s=%d\n", step, domain, code);
    return code == 0;
  }
  bool posix(const char* step, int code) const { return result(step, "errno", code); }
  bool status(const char* step, OSStatus code) const { return result(step, "OSStatus", code); }
  os_log_t handle;
  const bool printErrors;
};

}  // namespace crossdesk::microphone
