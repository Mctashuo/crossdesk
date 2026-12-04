/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-13
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MAC_INJECTED_EVENT_H_
#define _MAC_INJECTED_EVENT_H_

#include <ApplicationServices/ApplicationServices.h>

#include <atomic>
#include <cstdint>

namespace crossdesk {
// Shared by the keyboard/mouse injectors and the privacy input tap.
inline constexpr int64_t kCrossDeskInjectedEvent = 0x43524f5353444553;

// Modifier flags of the remote keys the keyboard injector currently holds.
inline std::atomic<uint64_t> g_injected_modifier_flags{0};

// Posts a pointer event with exactly the controller's modifiers. An event
// without explicit flags inherits every modifier held in the session, so a
// Command left down by any process turned plain clicks into Command-clicks
// (a Dock click then reveals the app in Finder instead of opening it).
inline void PostInjectedPointerEvent(CGEventRef event) {
  CGEventSetFlags(event, static_cast<CGEventFlags>(g_injected_modifier_flags.load()));
  CGEventSetIntegerValueField(event, kCGEventSourceUserData, kCrossDeskInjectedEvent);
  CGEventPost(kCGHIDEventTap, event);
}
}  // namespace crossdesk

#endif