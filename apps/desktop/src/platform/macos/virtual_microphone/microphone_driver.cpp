#include <mach/mach_time.h>

#include <aspl/Device.hpp>
#include <aspl/Driver.hpp>
#include <cstdlib>

#include "microphone_server.h"

namespace {
using namespace crossdesk::microphone;

struct Plugin;
Plugin* instance;  // Written by the singleton constructor before publishing its
                   // HAL interface.

struct Plugin final : aspl::DriverRequestHandler {
  Log log{"driver"};
  Input input;
  Server server{input, log, socketPath};
  std::shared_ptr<aspl::Context> context =
      std::make_shared<aspl::Context>(std::make_shared<aspl::Tracer>(aspl::Tracer::Mode::Noop));
  aspl::Driver driver{context};
  AudioObjectID deviceID{}, streamID{};
  uint64_t epoch{};
  double ticksPerSecond{};

  Plugin() {
    aspl::DeviceParameters params;
    params.Name = deviceName;
    params.DeviceUID = deviceUID;
    params.ModelUID = "cn.crossdesk.microphone.model";
    params.Manufacturer = "CrossDesk";
    params.ChannelCount = 1;
    params.SampleRate = rate;
    params.ZeroTimeStampPeriod = rate;
    // System Settings and apps that follow the system input only list input
    // devices that can be the default. It is input-only, so never a system
    // sound output.
    params.CanBeDefault = true;
    params.CanBeDefaultForSystemSounds = false;
    auto device = std::make_shared<aspl::Device>(context, params);
    aspl::StreamParameters stream;
    stream.Direction = aspl::Direction::Input;
    stream.Format = format();
    streamID = device->AddStreamAsync(stream)->GetID();
    deviceID = device->GetID();
    driver.GetPlugin()->AddDevice(device);
    driver.SetDriverHandler(this);

    // Keep libASPL's COM identity and property machinery. Its normal realtime
    // bridge looks up objects under a shared lock, and Device then takes
    // ioMutex_.
    auto* callbacks = *driver.GetReference();
    callbacks->GetZeroTimeStamp = timestamp;
    callbacks->WillDoIOOperation = willDo;
    callbacks->BeginIOOperation = boundary;
    callbacks->EndIOOperation = boundary;
    callbacks->DoIOOperation = render;
    instance = this;
  }

  OSStatus OnInitialize() override {
    mach_timebase_info_data_t tb{};
    auto rc = mach_timebase_info(&tb);
    if (!log.result("mach_timebase_info", "kern_return_t", rc) || !tb.numer || !tb.denom) {
      log.status("HAL initialize", kAudioHardwareUnspecifiedError);
      return kAudioHardwareUnspecifiedError;
    }
    ticksPerSecond = 1.0e9 * tb.denom / tb.numer;

    epoch = mach_absolute_time();
    os_log(log.handle,
           "HAL initialize device=%{public}s deviceID=%{public}u "
           "streamID=%{public}u process=%{public}s pid=%{public}d "
           "euid=%{public}u OSStatus=0",
           deviceName, deviceID, streamID, getprogname(), getpid(), geteuid());
    server.start();
    return noErr;  // Keep the device enumerable if the sandbox rejects IPC.
  }

  static OSStatus timestamp(AudioServerPlugInDriverRef, AudioObjectID id, UInt32, Float64* samples,
                            UInt64* host, UInt64* seed) {
    if (id != instance->deviceID) return kAudioHardwareBadDeviceError;
    // Fixed 48,000-frame periods on an always-running virtual clock. arm64
    // reads mach_absolute_time from the user-space clock on this target.
    uint64_t periods =
        static_cast<uint64_t>((mach_absolute_time() - instance->epoch) / instance->ticksPerSecond);
    *samples = static_cast<Float64>(periods) * rate;
    *host = instance->epoch + static_cast<uint64_t>(periods * instance->ticksPerSecond);
    *seed = 1;
    return noErr;
  }

  static OSStatus willDo(AudioServerPlugInDriverRef, AudioObjectID id, UInt32, UInt32 op,
                         Boolean* supported, Boolean* inPlace) {
    *supported = op == kAudioServerPlugInIOOperationReadInput;
    *inPlace = true;
    return id == instance->deviceID ? noErr : kAudioHardwareBadDeviceError;
  }

  static OSStatus boundary(AudioServerPlugInDriverRef, AudioObjectID id, UInt32, UInt32, UInt32,
                           const AudioServerPlugInIOCycleInfo*) {
    return id == instance->deviceID ? noErr : kAudioHardwareBadDeviceError;
  }

  static OSStatus render(AudioServerPlugInDriverRef, AudioObjectID id, AudioObjectID stream, UInt32,
                         UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle,
                         void* main, void*) {
    if (id != instance->deviceID || stream != instance->streamID)
      return kAudioHardwareBadObjectError;
    if (op != kAudioServerPlugInIOOperationReadInput)
      return kAudioHardwareUnsupportedOperationError;
    if (!main || !cycle) return kAudioHardwareIllegalOperationError;
    auto now = cycle->mCurrentTime.mHostTime;
    if (!now) now = cycle->mInputTime.mHostTime;
    instance->input.render(static_cast<float*>(main), frames, now);
    return noErr;
  }
};

}  // namespace

extern "C" __attribute__((visibility("default"))) void* CrossDeskMicrophoneFactory(CFAllocatorRef,
                                                                                   CFUUIDRef type) {
  static crossdesk::microphone::Log log{"driver"};
  if (!type || !CFEqual(type, kAudioServerPlugInTypeUUID)) {
    log.status("HAL factory type", kAudioHardwareUnsupportedOperationError);
    return nullptr;
  }
  try {
    static Plugin plugin;
    log.status("HAL factory", noErr);
    return plugin.driver.GetReference();
  } catch (...) {
    log.status("HAL factory", kAudioHardwareUnspecifiedError);
    return nullptr;
  }
}
