#ifndef CROSSDESK_INCOMING_SESSION_PUBLISHER_H_
#define CROSSDESK_INCOMING_SESSION_PUBLISHER_H_

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#ifdef __APPLE__
#include <map>
#include <memory>
#include <thread>
#endif

namespace crossdesk {

struct IncomingSessionSnapshot {
  struct Controller {
    std::string remote_id;
    uint64_t connection_seq;
    int64_t connected_at_ms;
    std::string host_name;
  };
  uint64_t generation = 0;
  std::vector<Controller> controllers;
};

// Guarded by the runtime's connection_status_mutex_, including Snapshot().
class IncomingSessionState {
 public:
  void ReportHostName(const std::string& id, const std::string& name);
  void SetConnected(const std::string& id, bool connected);
  void Disconnected(const std::string& id);
  IncomingSessionSnapshot Snapshot();

 private:
#ifdef __APPLE__
  struct Connection {
    uint64_t seq = 0;  // Zero until Connected; host info can arrive during negotiation.
    int64_t connected_at_ms = 0;
    std::string host_name;
  };
  std::map<std::string, Connection> connections_;
  uint64_t next_seq_ = 1;
  uint64_t generation_ = 0;
#endif
};

class IncomingSessionPublisher {
 public:
  using Warning = std::function<void(const std::string&)>;
  struct Options {
    std::chrono::milliseconds renewal{3000};
    std::chrono::milliseconds retry{1000};
    std::function<int64_t()> uptime_ms;
    // Called after closing the complete temporary file, before authorizing rename.
    std::function<void(uint64_t)> before_commit;
  };
  // The runtime owns Start/Stop. Concurrent callbacks may Submit until shutdown.
  // Callbacks must own their captures if blocked I/O outlives Stop's grace period.
  void Start(Warning warn, std::filesystem::path directory = {});
  void Start(Warning warn, std::filesystem::path directory, Options options);
  void Submit(IncomingSessionSnapshot snapshot);
  void Stop();
  ~IncomingSessionPublisher();

 private:
#ifdef __APPLE__
  struct Worker;
  std::shared_ptr<Worker> worker_;
  std::thread writer_;
#endif
};

}  // namespace crossdesk
#endif
