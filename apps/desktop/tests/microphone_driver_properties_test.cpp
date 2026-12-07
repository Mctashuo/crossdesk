#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <iostream>

namespace {
void Check(bool condition, const char* message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

template <class T>
T Property(AudioServerPlugInDriverRef driver, AudioObjectID id,
           AudioObjectPropertySelector selector,
           AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  AudioObjectPropertyAddress address{selector, scope, kAudioObjectPropertyElementMain};
  T value{};
  UInt32 size{};
  Check((*driver)->GetPropertyDataSize(driver, id, 0, &address, 0, nullptr, &size) == noErr &&
            size == sizeof(value),
        "property size");
  Check((*driver)->GetPropertyData(driver, id, 0, &address, 0, nullptr, sizeof(value), &size,
                                   &value) == noErr &&
            size == sizeof(value),
        "read property");
  return value;
}

void CheckText(AudioServerPlugInDriverRef driver, AudioObjectID id,
               AudioObjectPropertySelector selector, CFStringRef expected) {
  auto text = Property<CFStringRef>(driver, id, selector);
  Check(text && CFEqual(text, expected), "device string property");
  CFRelease(text);
}
}  // namespace

int main(int, char** argv) {
  const auto bundle =
      std::filesystem::canonical(argv[0]).parent_path() / "CrossDeskMicrophone.driver";
  const auto url = CFURLCreateFromFileSystemRepresentation(
      nullptr, reinterpret_cast<const UInt8*>(bundle.c_str()), bundle.native().size(), true);
  const auto plugin = CFPlugInCreate(nullptr, url);
  CFRelease(url);
  Check(plugin != nullptr, "load driver bundle");
  const auto factories =
      CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plugin);
  Check(factories && CFArrayGetCount(factories) == 1, "registered AudioServerPlugIn factory");
  const auto factory = static_cast<CFUUIDRef>(CFArrayGetValueAtIndex(factories, 0));
  const auto driver = static_cast<AudioServerPlugInDriverRef>(
      CFPlugInInstanceCreate(nullptr, factory, kAudioServerPlugInTypeUUID));
  Check(driver && *driver, "HAL factory");
  const auto device =
      Property<AudioObjectID>(driver, kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList);
  CheckText(driver, device, kAudioObjectPropertyName, CFSTR("CrossDesk Microphone"));
  CheckText(driver, device, kAudioObjectPropertyManufacturer, CFSTR("CrossDesk"));
  CheckText(driver, device, kAudioDevicePropertyDeviceUID, CFSTR("cn.crossdesk.microphone.device"));
  Check(Property<Float64>(driver, device, kAudioDevicePropertyNominalSampleRate) == 48000,
        "nominal rate");
  Check(Property<UInt32>(driver, device, kAudioDevicePropertyDeviceCanBeDefaultDevice,
                         kAudioObjectPropertyScopeInput) == 1,
        "can be the default input device");
  Check(Property<UInt32>(driver, device, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice,
                         kAudioObjectPropertyScopeInput) == 0,
        "cannot be the default system sounds device");
  const auto stream = Property<AudioObjectID>(driver, device, kAudioDevicePropertyStreams,
                                              kAudioObjectPropertyScopeInput);
  AudioObjectPropertyAddress outputs{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain};
  UInt32 bytes{};
  Check((*driver)->GetPropertyDataSize(driver, device, 0, &outputs, 0, nullptr, &bytes) == noErr &&
            bytes == 0,
        "input-only device");
  for (auto selector : {kAudioStreamPropertyPhysicalFormat, kAudioStreamPropertyVirtualFormat}) {
    const auto f = Property<AudioStreamBasicDescription>(driver, stream, selector);
    Check(f.mSampleRate == 48000 && f.mFormatID == kAudioFormatLinearPCM &&
              f.mFormatFlags == kAudioFormatFlagsNativeFloatPacked && f.mChannelsPerFrame == 1 &&
              f.mBitsPerChannel == 32 && f.mBytesPerFrame == 4 && f.mFramesPerPacket == 1 &&
              f.mBytesPerPacket == 4,
          "mono float32 PCM format");
  }

  // The factory has published the objects. Calling Initialize would start the
  // production listener.
  AudioServerPlugInIOCycleInfo cycle{};
  cycle.mCurrentTime.mHostTime = mach_absolute_time();
  std::array<float, 480> samples;
  samples.fill(1.f);
  Check((*driver)->DoIOOperation(driver, device, stream, 0, kAudioServerPlugInIOOperationReadInput,
                                 samples.size(), &cycle, samples.data(), nullptr) == noErr,
        "HAL ReadInput");
  Check(std::all_of(samples.begin(), samples.end(), [](float x) { return x == 0; }),
        "idle silence");
  CFRelease(factories);
  CFRelease(plugin);
  std::cout << "HAL factory, device properties and idle silence PASS\n";
}
