#ifndef CROSSDESK_INCOMING_SESSION_PUBLISHER_H_
#define CROSSDESK_INCOMING_SESSION_PUBLISHER_H_

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __APPLE__
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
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
  using HostNames = std::unordered_map<std::string, std::string>;
  void SetConnected(const std::string& id, bool connected, HostNames& names);
  IncomingSessionSnapshot Snapshot(const HostNames& names);

 private:
#ifdef __APPLE__
  struct Connection {
    uint64_t seq;
    int64_t connected_at_ms;
  };
  std::map<std::string, Connection> connected_;
  uint64_t next_seq_ = 1;
  uint64_t generation_ = 0;
#endif
};

class IncomingSessionPublisher {
 public:
  using Warning = std::function<void(const std::string&)>;
  // The runtime owns Start/Stop. Concurrent callbacks may Submit until shutdown.
  void Start(Warning warn, std::filesystem::path directory = {});
  void Submit(IncomingSessionSnapshot snapshot);
  void Stop();
  ~IncomingSessionPublisher();

 private:
#ifdef __APPLE__
  void Run();
  bool Write(const IncomingSessionSnapshot& snapshot, uint64_t revision);
  void Remove();
  std::filesystem::path directory_;
  Warning warn_;
  std::thread writer_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::optional<IncomingSessionSnapshot> pending_;
  uint64_t latest_generation_ = 0;
  bool stopping_ = false;
#endif
};

}  // namespace crossdesk
#endif
