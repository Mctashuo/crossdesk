#pragma once

#include <sys/stat.h>

#include <string>
#include <thread>

#include "microphone_protocol.h"

namespace crossdesk::microphone {

class Input {
 public:
  Input();
  // Only the server worker publishes. It may unmap the old ring after this returns.
  void setRing(Ring* ring);
  void render(float* out, uint32_t count, uint64_t now) noexcept;

 private:
  friend class Server;
  uint64_t timeoutTicks_;
  std::atomic<Ring*> active_{nullptr};
  std::atomic<uint64_t> readers_{0};
  std::atomic<uint64_t> pcmFrames_{0}, silentFrames_{0}, underrunFrames_{0};
};

bool checkPeerPath(const std::string& path, const Log& log,
                   int (*readStat)(const char*, struct stat*) = ::lstat);

class Server {
 public:
  using PeerCheck = bool (*)(int, const Log&);
  static bool checkPeer(int peer, const Log& log);
  Server(Input& input, const Log& log, std::string path, PeerCheck check = checkPeer)
      : input_(input), log_(log), path_(std::move(path)), check_(check) {}
  ~Server();
  void start();

 private:
  void run();
  Input& input_;
  const Log& log_;
  const std::string path_;
  const PeerCheck check_;
  std::atomic<bool> stopping_{false};
  std::thread worker_;
};

}  // namespace crossdesk::microphone
