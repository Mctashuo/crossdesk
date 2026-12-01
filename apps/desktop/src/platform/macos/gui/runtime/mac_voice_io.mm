#include "mac_voice_io.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "microphone_pcm.h"

namespace crossdesk {
namespace {
using namespace std::chrono_literals;
static_assert(std::atomic<size_t>::is_always_lock_free &&
              std::atomic<bool>::is_always_lock_free &&
              std::atomic<OSStatus>::is_always_lock_free);

// Single producer, single consumer. Full queues drop incoming samples;
// the producer never overwrites a block still owned by the render callback.
class PcmQueue {
 public:
  void Write(const char* data, size_t size) {
    const size_t end = end_.load(std::memory_order_relaxed);
    const size_t count = std::min(size, buffer_.size() - (end - read_.load(std::memory_order_acquire)));
    const size_t index = end % buffer_.size();
    const size_t first = std::min(count, buffer_.size() - index);
    std::memcpy(buffer_.data() + index, data, first);
    std::memcpy(buffer_.data(), data + first, count - first);
    end_.store(end + count, std::memory_order_release);
  }

  size_t Read(char* out, size_t size) {
    const size_t read = std::max(read_.load(std::memory_order_relaxed),
                                 discard_before_.load(std::memory_order_acquire));
    const size_t count = std::min(size, end_.load(std::memory_order_acquire) - read);
    const size_t index = read % buffer_.size();
    const size_t first = std::min(count, buffer_.size() - index);
    std::memcpy(out, buffer_.data() + index, first);
    std::memcpy(out + first, buffer_.data(), count - first);
    read_.store(read + count, std::memory_order_release);
    return count;
  }

  void ClearOnConsumer() {
    read_.store(end_.load(std::memory_order_acquire), std::memory_order_release);
  }

  void Discard() {
    discard_before_.store(end_.load(std::memory_order_acquire), std::memory_order_release);
  }

 private:
  std::array<char, 16384> buffer_{};
  std::atomic<size_t> read_{0}, end_{0}, discard_before_{0};
};

AudioDeviceID DefaultDevice(AudioObjectPropertySelector selector) {
  AudioObjectPropertyAddress address{selector, kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  AudioDeviceID device = kAudioObjectUnknown;
  UInt32 size = sizeof(device);
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr,
                                 &size, &device) != noErr) return kAudioObjectUnknown;
  return device;
}
}  // namespace

struct MacVoiceIO::Impl {
  Impl(std::shared_ptr<const std::atomic<bool>> grant, const std::atomic<bool>* allowed, SendFrame sender)
      : permit(std::move(grant)), playback_allowed(allowed), send(std::move(sender)),
        worker([this] { Run(); }) {}
  ~Impl() {
    stopping = true;
    worker.join();
  }

  const std::shared_ptr<const std::atomic<bool>> permit;
  const std::atomic<bool>* playback_allowed;
  SendFrame send;
  PcmQueue input, output;
  std::vector<char> scratch;
  AudioUnit unit = nullptr;
  std::atomic<bool> stopping{false}, running{false}, failed{false};
  // Test-only: CROSSDESK_MIC_TEST_TONE=<Hz> replaces capture with a sine wave
  // and leaves playback on SDL, for machines without a microphone.
  std::atomic<bool> test_tone{false};
  std::atomic<OSStatus> render_error{noErr};
  std::string failure;  // Published once by the worker through failed.
  std::thread worker;

  static OSStatus Capture(void* context, AudioUnitRenderActionFlags* flags,
                          const AudioTimeStamp* time, UInt32, UInt32 frames, AudioBufferList*) {
    auto& io = *static_cast<Impl*>(context);
    const size_t bytes = size_t(frames) * sizeof(int16_t);
    OSStatus error = kAudioUnitErr_TooManyFramesToProcess;
    if (!bytes || !io.permit->load()) return noErr;
    if (bytes <= io.scratch.size()) {
      AudioBufferList buffers{1, {{1, static_cast<UInt32>(bytes), io.scratch.data()}}};
      error = AudioUnitRender(io.unit, flags, time, 1, frames, &buffers);
      if (error == noErr) {
        auto& audio = buffers.mBuffers[0];
        if (*flags & kAudioUnitRenderAction_OutputIsSilence)
          std::memset(audio.mData, 0, audio.mDataByteSize);
        io.input.Write(static_cast<const char*>(audio.mData), audio.mDataByteSize);
      }
    }
    if (error != noErr) io.render_error.store(error, std::memory_order_relaxed);
    return error;
  }

  static OSStatus Play(void* context, AudioUnitRenderActionFlags*, const AudioTimeStamp*,
                       UInt32, UInt32, AudioBufferList* buffers) {
    auto& io = *static_cast<Impl*>(context);
    if (!buffers || buffers->mNumberBuffers != 1) return kAudio_ParamError;
    auto& buffer = buffers->mBuffers[0];
    if (!buffer.mDataByteSize) return noErr;
    if (!buffer.mData) return kAudio_ParamError;
    auto* out = static_cast<char*>(buffer.mData);
    const size_t read = io.output.Read(out, buffer.mDataByteSize);
    const size_t audible = io.playback_allowed->load(std::memory_order_relaxed) ? read : 0;
    std::memset(out + audible, 0, buffer.mDataByteSize - audible);
    return noErr;
  }

  bool Enabled() const { return !stopping && permit->load(); }

  bool Check(OSStatus err, const char* operation) {
    if (err == noErr) return true;
    failure = std::string(operation) + " (" + std::to_string(err) + ")";
    return false;
  }

  bool Open() {
    AudioComponentDescription desc{kAudioUnitType_Output, kAudioUnitSubType_VoiceProcessingIO,
                                   kAudioUnitManufacturer_Apple, 0, 0};
    const auto component = AudioComponentFindNext(nullptr, &desc);
    if (!component) {
      failure = "VoiceProcessingIO unavailable";
      return false;
    }
    if (!Check(AudioComponentInstanceNew(component, &unit), "AudioComponentInstanceNew")) return false;

    const auto set = [this](AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement bus,
                            const auto& value, const char* name) {
      return Check(AudioUnitSetProperty(unit, id, scope, bus, &value, sizeof(value)), name);
    };
    const UInt32 enabled = 1, play_enabled = playback_allowed ? 1 : 0;
    AudioStreamBasicDescription pcm{};
    FillOutASBDForLPCM(pcm, 48000, 1, 16, 16, false, false);
    const AURenderCallbackStruct capture{Capture, this}, play{Play, this};
    if (!set(kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, enabled, "enable input") ||
        !set(kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, play_enabled, "configure output") ||
        !set(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, pcm, "input PCM format") ||
        !set(kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 1, capture, "input callback"))
      return false;
    if (playback_allowed &&
        (!set(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, pcm, "output PCM format") ||
         !set(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, play, "output callback")))
      return false;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if (@available(macOS 14.0, *)) {
      const AUVoiceIOOtherAudioDuckingConfiguration ducking{false, kAUVoiceIOOtherAudioDuckingLevelMin};
      AudioUnitSetProperty(unit, kAUVoiceIOProperty_OtherAudioDuckingConfiguration,
                           kAudioUnitScope_Global, 0, &ducking, sizeof(ducking));
    }
#endif
    if (!Check(AudioUnitInitialize(unit), "AudioUnitInitialize")) return false;
    UInt32 maximum = 0, size = sizeof(maximum);
    if (!Check(AudioUnitGetProperty(unit, kAudioUnitProperty_MaximumFramesPerSlice,
                                    kAudioUnitScope_Global, 0, &maximum, &size), "maximum frames"))
      return false;
    scratch.resize(size_t(maximum) * sizeof(int16_t));
    render_error = noErr;
    if (!Enabled() || !Check(AudioOutputUnitStart(unit), "AudioOutputUnitStart")) return false;
    running = true;
    return true;
  }

  void Close() {
    running = false;
    if (unit) {
      AudioOutputUnitStop(unit);
      AudioUnitUninitialize(unit);
      AudioComponentInstanceDispose(unit);
      unit = nullptr;
    }
    input.ClearOnConsumer();
    output.ClearOnConsumer();
  }

  void Run() {
    try {
      Process();
    } catch (const std::exception& error) {
      failure = error.what();
    }
    Close();
    if (!failure.empty()) failed.store(true, std::memory_order_release);
  }

  void ProcessTestTone(double hz) {
    test_tone = true;
    running = true;
    std::array<int16_t, MicrophonePcmFramer::kFrameBytes / sizeof(int16_t)> frame{};
    double phase = 0;
    const double step = 2 * M_PI * hz / 48000.0;
    auto next = std::chrono::steady_clock::now();
    while (Enabled() && failure.empty()) {
      for (auto& sample : frame) {
        sample = static_cast<int16_t>(std::sin(phase) * 8192);
        phase = std::fmod(phase + step, 2 * M_PI);
      }
      if (!send(reinterpret_cast<const char*>(frame.data()), sizeof(frame))) failure = "audio send failed";
      next += 10ms;
      std::this_thread::sleep_until(next);
    }
    running = false;
  }

  void Process() {
    if (const char* tone = std::getenv("CROSSDESK_MIC_TEST_TONE")) {
      const double hz = std::atof(tone);
      if (hz > 0 && hz < 20000) {
        ProcessTestTone(hz);
        return;
      }
    }
    while (Enabled()) {
      // A fresh VPIO instance binds both system defaults. Sample the IDs on
      // this worker so no HAL listener can outlive an in-flight stop.
      const auto mic = DefaultDevice(kAudioHardwarePropertyDefaultInputDevice);
      const auto speaker = DefaultDevice(kAudioHardwarePropertyDefaultOutputDevice);
      if (!mic || (playback_allowed && !speaker)) {
        failure = "default audio device unavailable";
        break;
      }
      if (!Open()) break;
      MicrophonePcmFramer framer;
      auto next_check = std::chrono::steady_clock::now() + 200ms;
      std::array<char, MicrophonePcmFramer::kFrameBytes * 2> bytes;
      while (Enabled() && failure.empty()) {
        const auto now = std::chrono::steady_clock::now();
        const auto error = render_error.load(std::memory_order_relaxed);
        if (now >= next_check || error != noErr) {
          if (mic != DefaultDevice(kAudioHardwarePropertyDefaultInputDevice) ||
              speaker != DefaultDevice(kAudioHardwarePropertyDefaultOutputDevice)) break;
          if (!Check(error, "AudioUnitRender")) break;
          next_check = now + 200ms;
        }
        const size_t count = input.Read(bytes.data(), bytes.size());
        if (!count) {
          std::this_thread::sleep_for(2ms);
          continue;
        }
        framer.Push(bytes.data(), count, [this](const char* data, size_t size) {
          if (Enabled() && failure.empty() && !send(data, size)) failure = "audio send failed";
        });
      }
      Close();
      if (!failure.empty()) break;
    }
  }
};

MacVoiceIO::MacVoiceIO(std::shared_ptr<const std::atomic<bool>> permit,
                       const std::atomic<bool>* allowed, SendFrame send)
    : io_(std::make_unique<Impl>(std::move(permit), allowed, std::move(send))) {}
bool MacVoiceIO::Authorized() const { return io_->permit->load(); }
MacVoiceIO::~MacVoiceIO() = default;
bool MacVoiceIO::Running() const { return io_->running.load(); }
std::string MacVoiceIO::Failure() const {
  return io_->failed.load(std::memory_order_acquire) ? io_->failure : std::string{};
}
bool MacVoiceIO::TryPushPlayback(const char* pcm, size_t bytes) {
  if (!Authorized() || !Running() || io_->test_tone.load()) return false;
  if (pcm) io_->output.Write(pcm, bytes & ~size_t{1});
  return true;
}
void MacVoiceIO::DiscardPlayback() { io_->output.Discard(); }

}  // namespace crossdesk
