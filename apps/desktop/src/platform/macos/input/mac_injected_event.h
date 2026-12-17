/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-13
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MAC_INJECTED_EVENT_H_
#define _MAC_INJECTED_EVENT_H_

#include <ApplicationServices/ApplicationServices.h>

#include <cstdint>

#include "macos_modifier_keys.h"

namespace crossdesk {
// Shared by the keyboard/mouse injectors and the privacy input tap.
inline constexpr int64_t kCrossDeskInjectedEvent = 0x43524f5353444553;

inline void PostInjectedPointerEvent(CGEventRef event, CGEventFlags flags) {
  constexpr CGEventFlags mask = [] {
    CGEventFlags result = 0;
    for (const auto& pair : kMacModifierPairs)
      result |= pair.aggregate | pair.sides[0].mask | pair.sides[1].mask;
    return result;
  }();
  // Scroll events share the keyboard's HID source. Drop stale key classes
  // while preserving Caps Lock and non-coalesced motion.
  constexpr CGEventFlags key_classes = kCGEventFlagMaskSecondaryFn |
      kCGEventFlagMaskNumericPad | kCGEventFlagMaskHelp;
  CGEventSetFlags(event, (CGEventGetFlags(event) & ~(mask | key_classes)) | (flags & mask));
  if (CGEventGetType(event) != kCGEventScrollWheel)
    CGEventSetIntegerValueField(event, kCGEventSourceUserData, kCrossDeskInjectedEvent);
  CGEventPost(kCGHIDEventTap, event);
}
}  // namespace crossdesk

#endif
