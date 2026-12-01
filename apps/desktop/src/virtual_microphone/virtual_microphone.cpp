#include "virtual_microphone.h"

#if !defined(__APPLE__)
namespace crossdesk {
namespace {
class UnavailableMicrophone final : public VirtualMicrophone {
 public:
  void Open() override {}
  void Write(const int16_t*, size_t) override {}
  void Close() override {}
  VirtualMicrophoneState State() const override {
    return VirtualMicrophoneState::unsupported;
  }
};
}

std::unique_ptr<VirtualMicrophone> CreateVirtualMicrophone() {
  return std::make_unique<UnavailableMicrophone>();
}
}  // namespace crossdesk
#endif
