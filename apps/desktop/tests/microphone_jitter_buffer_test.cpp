#include "microphone_jitter_buffer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <vector>

using crossdesk::MicrophoneJitterBuffer;

namespace {
void Check(bool condition, const char* message) {
  if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}

void ChangeLease() {
  MicrophoneJitterBuffer buffer;
  std::vector<int16_t> old(2880, 16384), fresh(1440, -16384);
  std::array<float, 480> out{};
  buffer.Push(old.data(), old.size());
  buffer.Pull(out.data(), out.size());
  Check(out.back() == .5f, "first lease is playing");
  buffer.DiscardQueued();
  buffer.Push(fresh.data(), fresh.size());
  // A pull already in flight may have advanced the cursor after Close.
  buffer.Pull(out.data(), out.size());
  buffer.ResetPlayback();
  Check(buffer.BufferedFrames() == fresh.size(), "reset to new lease boundary");
  buffer.Pull(out.data(), out.size());
  Check(std::abs(out.front() + .5f / 240) < 1e-6f && out.back() == -.5f,
        "new lease fades in from silence without old samples");
}

void FadesAndOverflow() {
  MicrophoneJitterBuffer buffer;
  std::vector<int16_t> input(1440, 16384);
  std::vector<float> out(1800, -1.f);
  buffer.Push(input.data(), 1439);
  buffer.Pull(out.data(), 480);
  Check(std::all_of(out.begin(), out.begin() + 480, [](float x) { return x == 0; }) &&
        buffer.BufferedFrames() == 1439, "30 ms prebuffer");
  buffer.Push(input.data(), 1);
  buffer.Pull(out.data(), out.size());
  for (int i = 0; i < 240; ++i) {
    Check(std::abs(out[i] - 0.5f * (i + 1) / 240) < 1e-6f, "linear fade in");
    Check(std::abs(out[1440 + i] - 0.5f * (239 - i) / 240) < 1e-6f, "linear fade out");
  }
  Check(out[1439] == 0.5f && std::all_of(out.begin() + 1680, out.end(),
        [](float x) { return x == 0; }), "underflow silence");
  buffer.Push(input.data(), 1440);
  buffer.Pull(out.data(), 480);
  Check(out[0] > 0 && out[0] < .003f && out[239] == .5f, "recovery fade");
  std::vector<int16_t> burst(10000, 8192);
  std::fill(burst.end() - 2160, burst.end(), -16384);
  buffer.Push(burst.data(), burst.size());
  Check(buffer.BufferedFrames() == 2160, "overflow trims to the target band");
  buffer.Pull(out.data(), 480);
  Check(out[0] > .49f && out[239] == -.5f && out[479] == -.5f, "oldest samples discarded");
  for (int i = 1; i < 480; ++i)
    Check(std::abs(out[i] - out[i - 1]) < .005f, "overflow splice discontinuity");
}

void SimulateJitterAndLoss() {
  MicrophoneJitterBuffer buffer;
  std::array<int16_t, 480> packet;
  packet.fill(-16384);
  std::array<float, 480> output;
  float previous = 0;
  size_t audible = 0, silent = 0;
  for (int burst = 0; burst < 100; ++burst) {
    // Ten packets share an arrival time: their network delays range from
    // 10 to 100 ms. Drop one packet (10%) from each burst.
    for (int i = 0; i < 10; ++i)
      if (i != burst % 10) buffer.Push(packet.data(), packet.size());
    for (int i = 0; i < 10; ++i) {
      buffer.Pull(output.data(), output.size());
      for (float sample : output) {
        Check(std::abs(sample - previous) < .003f, "loss/recovery discontinuity");
        audible += sample == -.5f;
        silent += sample == 0;
        previous = sample;
      }
    }
  }
  Check(audible > 400000 && silent > 20000, "bursty loss must recover and conceal gaps");
}

void SimulateDrift(int ppm) {
  MicrophoneJitterBuffer buffer;
  std::array<int16_t, 480> wave;
  for (size_t i = 0; i < wave.size(); ++i)
    wave[i] = int16_t(16000 + 5000 * std::sin(6.283185307 * i / wave.size()));
  for (int i = 0; i < 3; ++i) buffer.Push(wave.data(), wave.size());
  std::array<int16_t, 481> packet;
  std::array<float, 480> output;
  int fraction = 0;
  size_t phase = 0;
  float previous = 0;
  int64_t produced = 1440, consumed_at_second = 0;
  for (int tick = 0; tick < 360000; ++tick) {
    fraction += 480 * ppm;
    const int count = 480 + fraction / 1000000;
    fraction %= 1000000;
    for (int i = 0; i < count; ++i) {
      packet[i] = wave[phase];
      if (++phase == wave.size()) phase = 0;
    }
    buffer.Push(packet.data(), count);
    produced += count;
    buffer.Pull(output.data(), output.size());
    const auto level = buffer.BufferedFrames();
    Check(level >= 950 && level <= 2890, "drift escaped target band");
    for (float sample : output) {
      Check(std::abs(sample - previous) < .008f, "drift correction discontinuity");
      Check(tick == 0 || sample > .3f, "unexpected silence during steady playback");
      previous = sample;
    }
    if ((tick + 1) % 100 == 0) {
      const int64_t consumed = produced - int64_t(level);
      Check(std::abs(consumed - consumed_at_second - 48000) <= 48, "drift correction rate");
      consumed_at_second = consumed;
    }
  }
  std::cout << ppm << " ppm, 3600 simulated seconds, final buffered frames: "
            << buffer.BufferedFrames() << '\n';
}
}

int main() {
  ChangeLease();
  FadesAndOverflow();
  SimulateJitterAndLoss();
  SimulateDrift(200);
  SimulateDrift(-200);
}
