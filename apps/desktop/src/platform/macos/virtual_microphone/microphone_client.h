#pragma once

#include "microphone_protocol.h"
#include "virtual_microphone.h"

namespace crossdesk::microphone {

// One socket and one mapping per handshake. Owned exclusively by the IPC
// worker.
class Connection {
 public:
  ~Connection();
  enum class Mode { stream, probe };
  bool connectTo(const char* path, Mode mode = Mode::stream);
  bool alive() const;
  Ring& ring() const { return *static_cast<Ring*>(mapping_->base); }

 private:
  Fd peer_;
  std::unique_ptr<Mapping> mapping_;
};

std::unique_ptr<VirtualMicrophone> makeClient(const char* socket, const char* bundle);
}  // namespace crossdesk::microphone
