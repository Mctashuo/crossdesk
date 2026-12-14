/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_BITRATE_LIMITS_H_
#define _VIDEO_BITRATE_LIMITS_H_

#include <algorithm>
#include <array>
#include <cstdint>

namespace crossdesk {

// Ceilings a controller can place on one session's video bitrate. Zero leaves
// the host's congestion control unbounded; the others are bits per second.
inline constexpr std::array<int, 10> kVideoBitrateLimitsBps{
    0,          2'000'000,  3'000'000,  5'000'000,  8'000'000,
    10'000'000, 15'000'000, 20'000'000, 30'000'000, 50'000'000};

inline bool IsVideoBitrateLimit(int64_t bps) {
  return std::find(kVideoBitrateLimitsBps.begin(), kVideoBitrateLimitsBps.end(), bps) !=
         kVideoBitrateLimitsBps.end();
}

// The tighter of two ceilings, where zero means none.
inline int CombineVideoBitrateLimits(int a, int b) {
  if (a <= 0) return std::max(b, 0);
  if (b <= 0) return a;
  return std::min(a, b);
}

}  // namespace crossdesk

#endif
