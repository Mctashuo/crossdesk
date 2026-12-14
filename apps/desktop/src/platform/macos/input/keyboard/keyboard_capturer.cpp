#include "keyboard_capturer.h"

#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDParameter.h>

#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <string>

#include "keyboard_converter.h"
#include "../mac_injected_event.h"
#include "../macos_modifier_keys.h"
#include "rd_log.h"

namespace crossdesk {

static OnKeyAction g_on_key_action = nullptr;
static void* g_user_ptr = nullptr;

static int VkCodeFromUnicode(UniChar ch) {
  if (ch >= 'a' && ch <= 'z') {
    return static_cast<int>(ch - 'a' + 'A');
  }
  if (ch >= 'A' && ch <= 'Z') {
    return static_cast<int>(ch);
  }
  if (ch >= '0' && ch <= '9') {
    return static_cast<int>(ch);
  }

  switch (ch) {
    case ' ':
      return 0x20;  // VK_SPACE
    case '-':
    case '_':
      return 0xBD;  // VK_OEM_MINUS
    case '=':
    case '+':
      return 0xBB;  // VK_OEM_PLUS
    case '[':
    case '{':
      return 0xDB;  // VK_OEM_4
    case ']':
    case '}':
      return 0xDD;  // VK_OEM_6
    case '\\':
    case '|':
      return 0xDC;  // VK_OEM_5
    case ';':
    case ':':
      return 0xBA;  // VK_OEM_1
    case '\'':
    case '"':
      return 0xDE;  // VK_OEM_7
    case ',':
    case '<':
      return 0xBC;  // VK_OEM_COMMA
    case '.':
    case '>':
      return 0xBE;  // VK_OEM_PERIOD
    case '/':
    case '?':
      return 0xBF;  // VK_OEM_2
    case '`':
    case '~':
      return 0xC0;  // VK_OEM_3
    default:
      return -1;
  }
}

static int ResolveVkCodeFromMacEvent(CGEventRef event, CGKeyCode key_code) {
  const auto it = CGKeyCodeToVkCode.find(key_code);
  if (it != CGKeyCodeToVkCode.end()) return it->second;
  UniChar chars[4]{};
  UniCharCount count = 0;
  CGEventKeyboardGetUnicodeString(event, 4, &count, chars);
  return count ? VkCodeFromUnicode(chars[0]) : -1;
}

bool PlatformKeyboardCapturer::ConsumeLocalFullscreenKey(CGKeyCode key_code,
                                                        CGEventRef event,
                                                        bool is_down) {
  return fullscreen_shortcut_.Handle(key_code, event, is_down,
      [this] { return RequestLocalFullscreen(g_user_ptr); });
}

CGEventFlags PlatformKeyboardCapturer::ModifierSides(CGEventFlags flags) const {
  CGEventFlags sides = 0;
  for (const auto& pair : kMacModifierPairs) {
    const auto& [left, right] = pair.sides;
    const auto mask = left.mask | right.mask;
    auto held = flags & mask;
    if (!held && (flags & pair.aggregate)) {
      held = modifier_keys_.PressedSides() & mask;
      if (!held) held = forwarded_modifier_sides_ & mask;
      if (!held) held = left.mask;
    }
    sides |= held;
  }
  return sides;
}

void PlatformKeyboardCapturer::SyncModifiers(CGEventFlags allowed_inferred) {
  CGEventFlags physical = 0;
  for (auto& [native, press] : presses_) {
    press.inferred_modifiers &= allowed_inferred;
    physical |= press.inferred_modifiers;
  }
  CGEventFlags desired = 0;
  for (const auto& pair : kMacModifierPairs) {
    for (const auto& side : pair.sides) {
      const auto held = presses_.find(side.key);
      if (held == presses_.end()) {
        if (physical & side.mask) desired |= side.mask;
        continue;
      }
      // A remapped physical key and a real key may own the same remote side.
      for (const auto& reported_pair : kMacModifierPairs)
        for (const auto& reported : reported_pair.sides)
          if (reported.vk == held->second.key.key_code) desired |= reported.mask;
    }
  }
  for (const auto& pair : kMacModifierPairs)
    for (const auto& side : pair.sides)
      if ((desired & ~forwarded_modifier_sides_) & side.mask)
        g_on_key_action(side.vk, true, 0, false, g_user_ptr);
  // When an event identifies the other side, keep the family held throughout.
  const auto released = forwarded_modifier_sides_ & ~desired;
  if (released) {
    for (const auto& pair : kMacModifierPairs) {
      for (const auto& side : pair.sides) {
        if (released & side.mask) g_on_key_action(side.vk, false, 0, false, g_user_ptr);
      }
    }
  }
  forwarded_modifier_sides_ = desired;
}

void PlatformKeyboardCapturer::ForwardKey(CGKeyCode native, KeyboardKey key,
                                         bool down, CGEventTimestamp time,
                                         CGEventFlags flags) {
  const auto it = presses_.find(native);
  if (it != presses_.end()) key = it->second.key;
  if (key.key_code <= 0) return;
  const bool captured = it != presses_.end();
  if (!down && captured) presses_.erase(it);
  if (IsKeyboardModifier(key.key_code)) {
    for (const auto& pair : kMacModifierPairs) {
      for (const auto& side : pair.sides) {
        if (side.key != native) continue;
        if (down) presses_.insert_or_assign(native, KeyPress{key, time});
        // A real edge takes ownership of this side. Keep an explicitly
        // reported opposite side if another chord still owns it.
        if (!down && !captured && !(forwarded_modifier_sides_ & side.mask))
          g_on_key_action(side.vk, false, 0, false, g_user_ptr);
        const auto family = pair.sides[0].mask | pair.sides[1].mask;
        SyncModifiers(~family | (flags & family & ~side.mask));
        return;
      }
    }
  }
  if (down) {
    // Posted shortcuts can carry Command/Ctrl only on the letter itself.
    // Hold their modifiers until the associated key(s) have been released.
    const auto sides = ModifierSides(flags);
    presses_.insert_or_assign(native, KeyPress{key, time, sides});
    if (sides || forwarded_modifier_sides_) SyncModifiers(sides);
  }
  g_on_key_action(key.key_code, down, key.scan_code, key.extended, g_user_ptr);
  if (!down && forwarded_modifier_sides_) SyncModifiers(~CGEventFlags{0});
}

bool PlatformKeyboardCapturer::CaptureLayoutText(CGKeyCode key, CGEventRef event, bool down) {
  auto held = presses_.find(key);
  const bool owns_text = held != presses_.end() && !held->second.key.key_code;
  if (!down) {
    if (owns_text) presses_.erase(held);
    return owns_text;
  }
  if (held != presses_.end() && !owns_text) return false;
  const auto flags = CGEventGetFlags(event);
  if (!UsesLayoutText() || !on_text_ ||
      (flags & (kCGEventFlagMaskCommand | kCGEventFlagMaskControl |
                kCGEventFlagMaskSecondaryFn | kCGEventFlagMaskNumericPad))) {
    dead_key_state_ = 0;
    return owns_text;
  }
  auto source = TISCopyCurrentKeyboardLayoutInputSource();
  if (!source) return owns_text;
  const auto data = static_cast<CFDataRef>(
      TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData));
  if (data != text_layout_ && (!data || !text_layout_ || !CFEqual(data, text_layout_))) {
    if (data) CFRetain(data);
    if (text_layout_) CFRelease(text_layout_);
    text_layout_ = data;
    dead_key_state_ = 0;
  }
  CFRelease(source);
  if (!text_layout_) return owns_text;
  UniChar chars[32];
  UniCharCount count = 0;
  const auto status = UCKeyTranslate(
      reinterpret_cast<const UCKeyboardLayout*>(CFDataGetBytePtr(text_layout_)), key,
      kUCKeyActionDown, (flags >> 16) & 0xff,
      CGEventGetIntegerValueField(event, kCGKeyboardEventKeyboardType),
      0, &dead_key_state_, 32, &count, chars);
  if (status != noErr || (!count && !dead_key_state_)) return owns_text;
  if (count) {
    if (chars[0] <= 0x20 || (chars[0] >= 0x7f && chars[0] < 0xa0) ||
        (chars[0] >= 0xf700 && chars[0] <= 0xf8ff)) return owns_text;
    auto string = CFStringCreateWithCharacters(nullptr, chars, count);
    if (!string) return owns_text;
    char utf8[sizeof(chars) * 2 + 1];
    const bool valid = CFStringGetCString(string, utf8, sizeof(utf8), kCFStringEncodingUTF8);
    CFRelease(string);
    if (!valid) return owns_text;
    if (forwarded_modifier_sides_) SyncModifiers(ModifierSides(flags));
    on_text_(utf8);
  }
  presses_.insert_or_assign(key, KeyPress{{}, CGEventGetTimestamp(event)});
  return true;
}

void PlatformKeyboardCapturer::ObserveKeyRelease(CGKeyCode native, CGEventTimestamp time) {
  const auto it = presses_.find(native);
  if (it == presses_.end()) return;
  if (!CapturedKeyPress<CGEventTimestamp>::IsLater(time, it->second.last_down)) return;
  const auto key = it->second.key;
  if (key.key_code) ForwardKey(native, key, false, time, 0);
  else presses_.erase(it);
}

void PlatformKeyboardCapturer::ObserveModifierFlags(CGEventFlags flags,
                                                    CGEventTimestamp time,
                                                    CGEventType type) {
  const auto physical = modifier_keys_.PressedSides();
  for (const auto& pair : kMacModifierPairs) {
    const auto sides = flags & (pair.sides[0].mask | pair.sides[1].mask);
    if (!sides && (flags & pair.aggregate)) continue;  // Side is unknown.
    for (const auto& side : pair.sides) {
      if (!(physical & side.mask) || (sides & side.mask)) continue;
      // A posted event can carry incomplete flags while hardware is held.
      if (CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, side.key)) continue;
      ObserveKeyRelease(side.key, time);
      if (!HasCapturedKey(side.key)) modifier_keys_.Forget(side.key);
    }
  }
  // A click or scroll can end a stale inferred hold, but cannot start one.
  if (forwarded_modifier_sides_ && type != kCGEventKeyDown &&
      type != kCGEventKeyUp && type != kCGEventFlagsChanged)
    SyncModifiers(ModifierSides(flags));
}

bool PlatformKeyboardCapturer::ForwardModifierEdges(CGEventFlags flags,
                                                   CGKeyCode key_code,
                                                   CGEventTimestamp time) {
  const auto edges = modifier_keys_.Apply(flags, key_code);
  if (!g_on_key_action) return false;
  bool captured = false;
  for (int i = 0; i < edges.count; ++i) {
    const auto& edge = edges.items[i];
    captured |= edge.is_down || HasCapturedKey(edge.physical);
    ForwardKey(edge.physical, {edge.vk_code}, edge.is_down, time, flags);
  }
  for (const auto& pair : kMacModifierPairs) {
    if (key_code != pair.sides[0].key && key_code != pair.sides[1].key) continue;
    const auto family = pair.sides[0].mask | pair.sides[1].mask;
    if (!(flags & pair.aggregate)) {
      // A posted shortcut may supply only an inferred modifier and its up.
      if (forwarded_modifier_sides_ & family) SyncModifiers(~family);
    } else {
      if (HasCapturedKey(key_code)) presses_.at(key_code).last_down = time;
      captured |= HasCapturedKey(pair.sides[0].key) || HasCapturedKey(pair.sides[1].key);
    }
  }
  return captured;
}

void PlatformKeyboardCapturer::ResumeAfterTapDisabled() {
  if (!keys_.port) return;
  // Quartz disables each tap separately; re-enabling one that is on is a no-op.
  for (auto* tap : {&keys_, &modifiers_, &releases_})
    if (tap->port) CGEventTapEnable(tap->port, true);
  // This runs inside the tap callback, so the resynchronized edges stay in
  // order with the key events around the gap. Only the HID state includes
  // modifiers this tap consumed; the combined session state never sees them.
  if (!g_on_key_action) return;
  const auto flags = CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState);
  if (!CaptureAllowed()) {
    ReleaseCapturedKeys(flags, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    return;
  }
  // Also release ordinary keys whose up went to the local system in the gap.
  for (auto it = presses_.begin(); it != presses_.end();) {
    const auto native = it->first;
    const auto key = (it++)->second.key;
    if (!IsKeyboardModifier(key.key_code) &&
        !CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, native)) {
      if (key.key_code) ForwardKey(native, key, false, 0, flags);
      else presses_.erase(native);
    }
  }
  ForwardModifierEdges(flags, kMacModifierKeyUnknown, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

CGEventRef eventCallback(CGEventTapProxy proxy, CGEventType type,
                         CGEventRef event, void* userInfo) {
  (void)proxy;
  PlatformKeyboardCapturer* keyboard_capturer = (PlatformKeyboardCapturer*)userInfo;
  if (type == kCGEventTapDisabledByTimeout ||
      type == kCGEventTapDisabledByUserInput) {
    // Releases typed while the tap was off went to the local system. Resume
    // at once and resynchronize, rather than leaving the remote keys held.
    if (keyboard_capturer) keyboard_capturer->ResumeAfterTapDisabled();
    return event;
  }
  if (!event) return event;
  if (CGEventGetIntegerValueField(event, kCGEventSourceUserData) ==
      kCrossDeskInjectedEvent) {
    return event;
  }
  if (!g_on_key_action) {
    return event;
  }

  if (!keyboard_capturer) {
    LOG_ERROR("keyboard_capturer is nullptr");
    return event;
  }

  const auto time = CGEventGetTimestamp(event);
  const auto flags = CGEventGetFlags(event);
  if (!keyboard_capturer->CaptureAllowed()) {
    keyboard_capturer->ReleaseCapturedKeys(flags, time);
    return event;
  }
  if (type != kCGEventKeyDown && type != kCGEventKeyUp && type != kCGEventFlagsChanged) {
    keyboard_capturer->ObserveModifierFlags(flags, time, type);
    return event;
  }
  const auto key_code = static_cast<CGKeyCode>(
      CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode));
  // A press delivered locally before pointer entry still needs its local up.
  const bool was_captured = keyboard_capturer->HasCapturedKey(key_code);
  if (type != kCGEventFlagsChanged || key_code == kVK_Function || key_code == kVK_CapsLock)
    keyboard_capturer->ObserveModifierFlags(flags, time, type);

  if (type == kCGEventKeyDown || type == kCGEventKeyUp) {
    const bool is_key_down = (type == kCGEventKeyDown);
    if (keyboard_capturer->ConsumeLocalFullscreenKey(key_code, event, is_key_down)) {
      return nullptr;
    }
    // A local press, or an up already handled by the process tap, has no
    // corresponding remote release. Never start a hold from a repeat.
    if (!was_captured && (!is_key_down ||
        CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat))) return event;
    if (keyboard_capturer->CaptureLayoutText(key_code, event, is_key_down)) return nullptr;
    if (key_code == kVK_ANSI_KeypadEnter) {
      // Keypad Enter shares VK_RETURN; the extended scan code keeps it
      // distinguishable from the main Enter key on the remote side.
      keyboard_capturer->ForwardKey(key_code, {0x0D, 0x1C, true}, is_key_down, time, flags);
    } else {
      const int vk_code = ResolveVkCodeFromMacEvent(event, key_code);
      keyboard_capturer->ForwardKey(key_code, {vk_code}, is_key_down, time, flags);
    }
  } else if (type == kCGEventFlagsChanged) {
    if (key_code == kVK_Function) return event;

    if (key_code == kVK_CapsLock) {
      const bool caps_lock_state =
          (flags & kCGEventFlagMaskAlphaShift) != 0;
      if (caps_lock_state != keyboard_capturer->caps_lock_flag_) {
        keyboard_capturer->caps_lock_flag_ = caps_lock_state;
        // Each lock-state change represents a complete press of Caps Lock.
        const int vk_code = CGKeyCodeToVkCode.at(kVK_CapsLock);
        g_on_key_action(vk_code, true, 0, false, g_user_ptr);
        g_on_key_action(vk_code, false, 0, false, g_user_ptr);
      }
      return nullptr;
    }

    if (!keyboard_capturer->ForwardModifierEdges(flags, key_code, time) && !was_captured)
      return event;
  }

  return nullptr;
}

void PlatformKeyboardCapturer::ReleaseCapturedKeys(CGEventFlags flags, CGEventTimestamp time) {
  last_local_event_ = time;
  for (const auto& [native, press] : presses_) {
    const auto& key = press.key;
    if (key.key_code && !IsKeyboardModifier(key.key_code))
      g_on_key_action(key.key_code, false, key.scan_code, key.extended, g_user_ptr);
  }
  presses_.clear();
  if (forwarded_modifier_sides_) SyncModifiers(0);
  dead_key_state_ = 0;
  fullscreen_shortcut_ = {};
  modifier_keys_.Reset(flags);
  caps_lock_flag_ = (flags & kCGEventFlagMaskAlphaShift) != 0;
}

// A key-up missed by the session tap may still be delivered to this process.
static CGEventRef ProcessReleaseCallback(CGEventTapProxy, CGEventType type,
                                         CGEventRef event, void* context) {
  auto* capture = static_cast<PlatformKeyboardCapturer*>(context);
  if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
    if (capture) capture->ResumeAfterTapDisabled();
    return event;
  }
  if (!g_on_key_action || !event ||
      (type != kCGEventKeyUp && type != kCGEventFlagsChanged) ||
      CGEventGetIntegerValueField(event, kCGEventSourceUserData) ==
          kCrossDeskInjectedEvent) return event;
  const auto time = CGEventGetTimestamp(event);
  if (type == kCGEventFlagsChanged)
    capture->ObserveModifierFlags(CGEventGetFlags(event), time, type);
  else
    capture->ObserveKeyRelease(static_cast<CGKeyCode>(
        CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode)), time);
  return event;
}

bool PlatformKeyboardCapturer::HandleWindowKey(CGEventRef event) {
  if (!event || !keys_.port || !g_on_key_action) return false;
  const auto type = CGEventGetType(event);
  if (type != kCGEventKeyDown && type != kCGEventKeyUp && type != kCGEventFlagsChanged)
    return false;

  // The session tap consumes captured presses. A key that still reaches the
  // focused window can be missing from the tap even while it reports enabled.
  // Do not recapture a local press if the pointer returned to the stream
  // between the tap and AppKit dispatch.
  const auto time = CGEventGetTimestamp(event);
  if (last_local_event_ && time <= last_local_event_) return false;
  const auto key = static_cast<CGKeyCode>(
      CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode));
  const auto it = presses_.find(key);
  if (it != presses_.end() &&
      !CapturedKeyPress<CGEventTimestamp>::IsLater(time, it->second.last_down))
    return false;
  return eventCallback(nullptr, type, event, this) == nullptr;
}

bool PlatformKeyboardCapturer::EventTap::Install(CFMachPortRef tap) {
  if (!tap) return false;
  port = tap;
  source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, port, 0);
  if (!source) {
    Reset();
    return false;
  }
  CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
  CGEventTapEnable(port, true);
  return true;
}

void PlatformKeyboardCapturer::EventTap::Reset() {
  if (!port) return;
  CGEventTapEnable(port, false);
  if (source) {
    CFRunLoopRemoveSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
    CFRelease(source);
    source = nullptr;
  }
  CFMachPortInvalidate(port);
  CFRelease(port);
  port = nullptr;
}

PlatformKeyboardCapturer::PlatformKeyboardCapturer() = default;

PlatformKeyboardCapturer::~PlatformKeyboardCapturer() { Unhook(); }

int PlatformKeyboardCapturer::Hook(OnKeyAction on_key_action, void* user_ptr) {
  if (keys_.port) return 0;

  g_on_key_action = on_key_action;
  g_user_ptr = user_ptr;

  // Quartz can remove disallowed events from a mask and still return a valid
  // port. Keep flags and pointer events from hiding a lack of keyboard access.
  constexpr auto key_mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp);
  constexpr auto modifier_mask = CGEventMaskBit(kCGEventFlagsChanged) |
      CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventRightMouseDown) |
      CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventScrollWheel);
  auto install = [this](EventTap& tap, CGEventMask mask) {
    return tap.Install(CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap,
                                        kCGEventTapOptionDefault, mask, eventCallback, this));
  };
  if (!install(keys_, key_mask) || !install(modifiers_, modifier_mask)) {
    LOG_ERROR("Failed to install macOS {} event tap", keys_.port ? "modifier" : "keyboard");
    Unhook();
    return -1;
  }

  CGEventFlags current_flags =
      CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState);
  caps_lock_flag_ = (current_flags & kCGEventFlagMaskAlphaShift) != 0;
  for (const auto& pair : kMacModifierPairs) {
    auto held = current_flags & (pair.sides[0].mask | pair.sides[1].mask);
    if (!held && (current_flags & pair.aggregate)) {
      for (const auto& side : pair.sides) {
        if (CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, side.key))
          held |= side.mask;
      }
    }
    current_flags |= held;
  }
  modifier_keys_.Reset(current_flags);

  if (on_key_action) {
    constexpr auto release_mask = CGEventMaskBit(kCGEventKeyUp) | CGEventMaskBit(kCGEventFlagsChanged);
    releases_.Install(CGEventTapCreateForPid(getpid(), kCGTailAppendEventTap,
        kCGEventTapOptionListenOnly, release_mask, ProcessReleaseCallback, this));
  }
  return 0;
}

int PlatformKeyboardCapturer::Unhook() {
  releases_.Reset();
  modifiers_.Reset();
  keys_.Reset();
  last_local_event_ = 0;
  presses_.clear();
  forwarded_modifier_sides_ = 0;
  if (text_layout_) CFRelease(text_layout_);
  text_layout_ = nullptr;
  dead_key_state_ = 0;
  fullscreen_shortcut_ = {};
  g_on_key_action = nullptr;
  g_user_ptr = nullptr;

  return 0;
}

inline bool IsFunctionKey(int key_code) {
  switch (key_code) {
    case 0x7A:
    case 0x78:
    case 0x63:
    case 0x76:
    case 0x60:
    case 0x61:
    case 0x62:
    case 0x64:
    case 0x65:
    case 0x6D:
    case 0x67:
    case 0x6F:
      return true;
    default:
      return false;
  }
}

CGEventFlags ToCGEventFlags(uint32_t injected_flags) {
  CGEventFlags flags = 0;
  if ((injected_flags & kMacInjectedModifierShift) != 0) {
    flags |= kCGEventFlagMaskShift;
  }
  if ((injected_flags & kMacInjectedModifierControl) != 0) {
    flags |= kCGEventFlagMaskControl;
  }
  if ((injected_flags & kMacInjectedModifierOption) != 0) {
    flags |= kCGEventFlagMaskAlternate;
  }
  if ((injected_flags & kMacInjectedModifierCommand) != 0) {
    flags |= kCGEventFlagMaskCommand;
  }
  return flags;
}

static bool NextMacCapsLockState(bool cg_event_locked, bool hid_locked) {
  // On headless Macs without a physical HID keyboard, IOHID can keep reporting
  // false after Caps Lock is enabled. The CG event source still reflects the
  // visible state, so include both observations when deciding the next state.
  return !(cg_event_locked || hid_locked);
}

static bool ToggleMacCapsLockState(bool& caps_locked) {
  io_service_t service = IOServiceGetMatchingService(
      kIOMainPortDefault, IOServiceMatching(kIOHIDSystemClass));
  if (!service) {
    return false;
  }
  io_connect_t connect = IO_OBJECT_NULL;
  kern_return_t kr = IOServiceOpen(service, mach_task_self(),
                                   kIOHIDParamConnectType, &connect);
  IOObjectRelease(service);
  if (kr != KERN_SUCCESS || connect == IO_OBJECT_NULL) {
    return false;
  }
  bool locked = false;
  kr = IOHIDGetModifierLockState(connect, kIOHIDCapsLockState, &locked);
  if (kr == KERN_SUCCESS) {
    caps_locked = NextMacCapsLockState(caps_locked, locked);
    kr = IOHIDSetModifierLockState(connect, kIOHIDCapsLockState, caps_locked);
  }
  IOServiceClose(connect);
  return kr == KERN_SUCCESS;
}

int PlatformKeyboardCapturer::SendKeyboardCommand(int key_code, bool is_down,
                                                 uint32_t scan_code,
                                                 bool extended) {
  auto key_it = vkCodeToCGKeyCode.find(key_code);
  if (key_it != vkCodeToCGKeyCode.end()) {
    const bool keypad_enter =
        key_code == 0x0D && extended && (scan_code & 0xFFu) == 0x1C;
    const CGKeyCode cg_key_code = keypad_enter
        ? static_cast<CGKeyCode>(kVK_ANSI_KeypadEnter)
        : static_cast<CGKeyCode>(key_it->second);

    CGEventSourceRef source =
        CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (!source) {
      LOG_ERROR("CGEventSourceCreate failed");
      return -1;
    }
    CGEventRef event = CGEventCreateKeyboardEvent(source, cg_key_code, is_down);
    CFRelease(source);
    if (!event) {
      LOG_ERROR("CGEventCreateKeyboardEvent failed");
      return -1;
    }

    bool caps_locked =
        (CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState) &
         kCGEventFlagMaskAlphaShift) != 0;
    if (cg_key_code == kVK_CapsLock && is_down &&
        !ToggleMacCapsLockState(caps_locked)) {
      CFRelease(event);
      LOG_ERROR("ToggleMacCapsLockState failed");
      return -1;
    }

    const auto modifier_flags = ToCGEventFlags(injected_modifier_state_.Update(key_code, is_down));
    CGEventFlags flags = modifier_flags;
    if (caps_locked) {
      flags |= kCGEventFlagMaskAlphaShift;
    }
    if (keypad_enter) flags |= kCGEventFlagMaskNumericPad;
    // Physical arrow events carry both flags. macOS uses them to match the
    // user's Mission Control and Spaces shortcuts in the normal event stream.
    if (cg_key_code == kVK_LeftArrow || cg_key_code == kVK_RightArrow ||
        cg_key_code == kVK_DownArrow || cg_key_code == kVK_UpArrow) {
      flags |= kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn;
    }
    CGEventSetFlags(event, flags);
    CGEventSetIntegerValueField(event, kCGEventSourceUserData,
                               kCrossDeskInjectedEvent);
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);

    // F1-F12 keys often require the FN key to be pressed on Mac keyboards, so
    // we simulate the FN key release when an F1-F12 key is released.
    if (IsFunctionKey(cg_key_code) && !is_down) {
      CGEventRef fn_release_event =
          CGEventCreateKeyboardEvent(NULL, fn_key_code_, false);
      if (!fn_release_event) {
        LOG_ERROR("CGEventCreateKeyboardEvent failed for fn release");
        return -1;
      }
      // Without explicit flags it would copy a Command still being released.
      CGEventSetFlags(fn_release_event, modifier_flags);
      CGEventSetIntegerValueField(fn_release_event, kCGEventSourceUserData,
                                 kCrossDeskInjectedEvent);
      CGEventPost(kCGHIDEventTap, fn_release_event);
      CFRelease(fn_release_event);
    }
  }

  return 0;
}
int PlatformKeyboardCapturer::SendTextCommand(const std::string& text) {
  if (text.empty() || text.size() > kMaxTextInputBytes) return -1;
  CFStringRef string = CFStringCreateWithBytes(
      kCFAllocatorDefault, reinterpret_cast<const UInt8*>(text.data()),
      text.size(), kCFStringEncodingUTF8, false);
  if (!string) return -1;
  const CFIndex length = CFStringGetLength(string);
  std::vector<UniChar> characters(length);
  CFStringGetCharacters(string, CFRangeMake(0, length), characters.data());
  CFRelease(string);
  for (CFIndex index = 0; index < length;) {
    const UniChar character = characters[index];
    if (character == '\n' || character == '\r' || character == '\t') {
      const int key = character == '\t' ? 0x09 : 0x0D;
      SendKeyboardCommand(key, true, 0, false);
      SendKeyboardCommand(key, false, 0, false);
      ++index;
      if (character == '\r' && index < length && characters[index] == '\n') ++index;
      continue;
    }
    // Keep surrogate pairs together. Separate events let apps handle long
    // dictation results without CGEvent's small inline Unicode buffer limit.
    const CFIndex count = CFStringIsSurrogateHighCharacter(character) &&
                                  index + 1 < length ? 2 : 1;
    CGEventRef down = CGEventCreateKeyboardEvent(nullptr, 0, true);
    CGEventRef up = CGEventCreateKeyboardEvent(nullptr, 0, false);
    if (!down || !up) {
      if (down) CFRelease(down);
      if (up) CFRelease(up);
      return -1;
    }
    for (CGEventRef event : {down, up}) {
      CGEventSetFlags(event, 0);
      CGEventKeyboardSetUnicodeString(event, count, characters.data() + index);
      CGEventSetIntegerValueField(event, kCGEventSourceUserData,
                                 kCrossDeskInjectedEvent);
      CGEventPost(kCGHIDEventTap, event);
      CFRelease(event);
    }
    index += count;
  }
  return 0;
}

}  // namespace crossdesk
