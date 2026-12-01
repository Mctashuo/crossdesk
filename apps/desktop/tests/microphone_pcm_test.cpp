#include "microphone_pcm.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <vector>

int main() {
  crossdesk::MicrophonePcmFramer framer;
  std::vector<char> source(960 * 19), frames;
  for (size_t i = 0; i < source.size(); ++i) source[i] = static_cast<char>(i % 239);
  bool valid = true;
  auto emit = [&](const char* data, size_t size) {
    valid &= size == 960;
    frames.insert(frames.end(), data, data + size);
  };
  framer.Push(nullptr, 0, emit);
  const std::array<size_t, 8> chunks{1, 958, 1, 1927, 23, 3840, 959, 960};
  size_t pos = 0, step = 0;
  while (pos < source.size()) {
    const auto size = std::min(chunks[step++ % chunks.size()], source.size() - pos);
    framer.Push(source.data() + pos, size, emit);
    pos += size;
    if (!valid || frames.size() != (pos / 960) * 960 ||
        !std::equal(frames.begin(), frames.end(), source.begin())) {
      std::cerr << "PCM frame size or bytes differ at offset " << pos << '\n';
      return 1;
    }
  }
  std::cout << "Microphone PCM framing: PASS\n";
  return 0;
}
