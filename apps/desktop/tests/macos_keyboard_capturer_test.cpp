#include <Carbon/Carbon.h>

#include <iostream>
#include <utility>
#include <vector>

// Exercise the system event callback directly with unposted CoreGraphics events.
#define _RD_LOG_H_
#define LOG_ERROR(...) ((void)0)
#define LOG_DEBUG(...) ((void)0)
#include "../src/platform/macos/input/keyboard/keyboard_capturer.cpp"

namespace {

using KeyEvents = std::vector<std::pair<int, bool>>;

void RecordKey(int key, bool down, uint32_t, bool, void* data) {
  static_cast<KeyEvents*>(data)->emplace_back(key, down);
}

bool ExpectFlagsChanged(const char* name,
                        crossdesk::PlatformKeyboardCapturer& capturer,
                        KeyEvents& forwarded, CGKeyCode key, CGEventFlags flags,
                        const KeyEvents& expected,
                        bool expect_local = false) {
  forwarded.clear();
  CGEventRef event = CGEventCreateKeyboardEvent(nullptr, key, true);
  if (!event) {
    std::cerr << name << ": failed to create keyboard event\n";
    return false;
  }
  CGEventSetType(event, kCGEventFlagsChanged);
  CGEventSetFlags(event, flags);
  const auto result =
      crossdesk::eventCallback(nullptr, CGEventGetType(event), event, &capturer);
  const bool disposition_matches = result == (expect_local ? event : nullptr);
  CFRelease(event);

  if (!disposition_matches) {
    std::cerr << name << ": expected event to be "
              << (expect_local ? "passed through locally" : "consumed") << '\n';
    return false;
  }
  if (forwarded == expected) return true;

  std::cerr << name << ": expected " << expected.size() << " key events, got";
  for (const auto& [code, down] : forwarded) {
    std::cerr << " 0x" << std::hex << code << (down ? " down" : " up");
  }
  std::cerr << '\n';
  return false;
}

}  // namespace

int main() {
  KeyEvents forwarded;
  crossdesk::PlatformKeyboardCapturer capturer;
  crossdesk::g_on_key_action = RecordKey;
  crossdesk::g_user_ptr = &forwarded;

  const KeyEvents caps_lock_press{{0x14, true}, {0x14, false}};
  bool ok = true;
  ok &= ExpectFlagsChanged("Fn down", capturer, forwarded, kVK_Function,
                           kCGEventFlagMaskSecondaryFn, {}, true);
  ok &= ExpectFlagsChanged("Fn up", capturer, forwarded, kVK_Function, 0, {},
                           true);
  ok &= ExpectFlagsChanged("Caps Lock on", capturer, forwarded, kVK_CapsLock,
                           kCGEventFlagMaskAlphaShift, caps_lock_press);
  ok &= ExpectFlagsChanged("Repeated Caps Lock state", capturer, forwarded,
                           kVK_CapsLock, kCGEventFlagMaskAlphaShift, {});
  ok &= ExpectFlagsChanged("Shift down", capturer, forwarded, kVK_Shift,
                           kCGEventFlagMaskAlphaShift | kCGEventFlagMaskShift,
                           {{0xA0, true}});
  ok &= ExpectFlagsChanged("Caps Lock off with Shift held", capturer, forwarded,
                           kVK_CapsLock, kCGEventFlagMaskShift, caps_lock_press);
  ok &= ExpectFlagsChanged("Shift up", capturer, forwarded, kVK_Shift, 0,
                           {{0xA0, false}});

  // Hardware reports which side is held; every edge keeps its own key.
  constexpr CGEventFlags kLeftCmd = 0x08, kRightCmd = 0x10, kRightCtrl = 0x2000;
  const CGEventFlags cmd = kCGEventFlagMaskCommand;
  ok &= ExpectFlagsChanged("Left Command down", capturer, forwarded, kVK_Command,
                           cmd | kLeftCmd, {{0x5B, true}});
  ok &= ExpectFlagsChanged("Right Command down", capturer, forwarded,
                           kVK_RightCommand, cmd | kLeftCmd | kRightCmd,
                           {{0x5C, true}});
  ok &= ExpectFlagsChanged("Left Command up while right held", capturer,
                           forwarded, kVK_Command, cmd | kRightCmd,
                           {{0x5B, false}});
  ok &= ExpectFlagsChanged("Right Command up", capturer, forwarded,
                           kVK_RightCommand, 0, {{0x5C, false}});

  // Synthetic events without side bits must still release what was pressed.
  ok &= ExpectFlagsChanged("Bare left Command down", capturer, forwarded,
                           kVK_Command, cmd, {{0x5B, true}});
  ok &= ExpectFlagsChanged("Bare right Command down", capturer, forwarded,
                           kVK_RightCommand, cmd, {});
  ok &= ExpectFlagsChanged("Bare left Command up", capturer, forwarded,
                           kVK_Command, cmd, {});
  ok &= ExpectFlagsChanged("Bare right Command up releases the held key",
                           capturer, forwarded, kVK_RightCommand, 0,
                           {{0x5B, false}});

  // A flags change naming another key must not release the wrong key.
  ok &= ExpectFlagsChanged("Command down", capturer, forwarded, kVK_Command,
                           cmd | kLeftCmd, {{0x5B, true}});
  ok &= ExpectFlagsChanged("Command cleared by a non-modifier keycode",
                           capturer, forwarded, kVK_ANSI_A, 0, {{0x5B, false}});
  ok &= ExpectFlagsChanged("Two families in one change", capturer, forwarded,
                           kVK_Command, cmd | kCGEventFlagMaskShift,
                           {{0xA0, true}, {0x5B, true}});
  ok &= ExpectFlagsChanged("Both families released", capturer, forwarded,
                           kVK_ANSI_A, 0, {{0xA0, false}, {0x5B, false}});
  ok &= ExpectFlagsChanged("Right Control down", capturer, forwarded,
                           kVK_RightControl,
                           kCGEventFlagMaskControl | kRightCtrl, {{0xA3, true}});
  ok &= ExpectFlagsChanged("Right Control up", capturer, forwarded,
                           kVK_RightControl, 0, {{0xA3, false}});

  // Caps Lock remapped to Right Control, with Right Control remapped to Right
  // Command, arrives as the Right Command keycode with Control flags. Users
  // rely on it acting as Command on the remote host, press and release alike.
  // It is reported as Left Command: injected events carry their side, and a
  // host hotkey bound to Right Command alone must not fire from this key.
  ok &= ExpectFlagsChanged("Remapped Caps Lock down", capturer, forwarded,
                           kVK_RightCommand,
                           kCGEventFlagMaskControl | kRightCtrl, {{0x5B, true}});
  ok &= ExpectFlagsChanged("Shift while remapped key held", capturer, forwarded,
                           kVK_Shift,
                           kCGEventFlagMaskControl | kRightCtrl |
                               kCGEventFlagMaskShift | 0x02,
                           {{0xA0, true}});
  ok &= ExpectFlagsChanged("Shift up while remapped key held", capturer,
                           forwarded, kVK_Shift,
                           kCGEventFlagMaskControl | kRightCtrl, {{0xA0, false}});
  ok &= ExpectFlagsChanged("Remapped Caps Lock up", capturer, forwarded,
                           kVK_RightCommand, 0, {{0x5B, false}});
  // The inferred Control on a letter is the same physical key as the
  // captured remap. It must not give the remote shortcut an extra Control.
  ok &= ExpectFlagsChanged("Remapped key starts a chord", capturer, forwarded,
                           kVK_RightCommand, kCGEventFlagMaskControl | kRightCtrl, {{0x5B, true}});
  forwarded.clear();
  capturer.ForwardKey(kVK_ANSI_A, {0x41}, true, 1, kCGEventFlagMaskControl | kRightCtrl);
  capturer.ForwardKey(kVK_ANSI_A, {0x41}, false, 2, kCGEventFlagMaskControl | kRightCtrl);
  if (forwarded != KeyEvents{{0x41, true}, {0x41, false}}) {
    std::cerr << "Remapped chord forwarded an extra modifier\n";
    ok = false;
  }
  ok &= ExpectFlagsChanged("Remapped chord releases Command", capturer, forwarded,
                           kVK_RightCommand, 0, {{0x5B, false}});
  // The plain Right Control key keeps reporting itself afterwards.
  ok &= ExpectFlagsChanged("Right Control down after remap", capturer,
                           forwarded, kVK_RightControl,
                           kCGEventFlagMaskControl | kRightCtrl, {{0xA3, true}});
  ok &= ExpectFlagsChanged("Right Control up after remap", capturer, forwarded,
                           kVK_RightControl, 0, {{0xA3, false}});
  // A keycode whose own family is also set is a real chord, not a remap.
  ok &= ExpectFlagsChanged("Command keycode with Command flags", capturer,
                           forwarded, kVK_RightCommand,
                           cmd | kRightCmd, {{0x5C, true}});
  ok &= ExpectFlagsChanged("Control joins with Command keycode", capturer,
                           forwarded, kVK_RightCommand,
                           cmd | kRightCmd | kCGEventFlagMaskControl | kRightCtrl,
                           {{0xA3, true}});
  ok &= ExpectFlagsChanged("Chord released", capturer, forwarded,
                           kVK_ANSI_A, 0, {{0xA3, false}, {0x5C, false}});

  const CGEventFlags ctrl = kCGEventFlagMaskControl | kRightCtrl;
  // The remapped key and the real Right Command are separate remote keys,
  // released in either order.
  ok &= ExpectFlagsChanged("Remapped key down", capturer, forwarded,
                           kVK_RightCommand, ctrl, {{0x5B, true}});
  ok &= ExpectFlagsChanged("Real Right Command joins", capturer, forwarded,
                           kVK_RightCommand, ctrl | cmd | kRightCmd, {{0x5C, true}});
  ok &= ExpectFlagsChanged("Real Right Command up first", capturer, forwarded,
                           kVK_RightCommand, ctrl, {{0x5C, false}});
  ok &= ExpectFlagsChanged("Remapped key up last", capturer, forwarded,
                           kVK_RightCommand, 0, {{0x5B, false}});
  ok &= ExpectFlagsChanged("Remapped key down again", capturer, forwarded,
                           kVK_RightCommand, ctrl, {{0x5B, true}});
  ok &= ExpectFlagsChanged("Real Right Command joins again", capturer,
                           forwarded, kVK_RightCommand, ctrl | cmd | kRightCmd,
                           {{0x5C, true}});
  ok &= ExpectFlagsChanged("Remapped key up first", capturer, forwarded,
                           kVK_RightCommand, cmd | kRightCmd, {{0x5B, false}});
  ok &= ExpectFlagsChanged("Real Right Command up last", capturer, forwarded,
                           kVK_RightCommand, 0, {{0x5C, false}});

  // With Left Command already held, the remapped key shares its remote key:
  // the key stays down until the last of them is released.
  ok &= ExpectFlagsChanged("Left Command held", capturer, forwarded,
                           kVK_Command, cmd | kLeftCmd, {{0x5B, true}});
  ok &= ExpectFlagsChanged("Remapped key with Left Command held", capturer,
                           forwarded, kVK_RightCommand,
                           cmd | kLeftCmd | ctrl, {});
  ok &= ExpectFlagsChanged("Remapped key up with Left Command held", capturer,
                           forwarded, kVK_RightCommand, cmd | kLeftCmd, {});
  ok &= ExpectFlagsChanged("Left Command up", capturer, forwarded, kVK_Command,
                           0, {{0x5B, false}});

  // A coalesced event that releases the named key and presses another family
  // is not a remap.
  ok &= ExpectFlagsChanged("Left Command held before coalesced change",
                           capturer, forwarded, kVK_Command, cmd | kLeftCmd,
                           {{0x5B, true}});
  ok &= ExpectFlagsChanged("Command up and Control down in one event",
                           capturer, forwarded, kVK_Command,
                           kCGEventFlagMaskControl | 0x01,
                           {{0x5B, false}, {0xA2, true}});
  ok &= ExpectFlagsChanged("Left Control up", capturer, forwarded, kVK_Control,
                           0, {{0xA2, false}});
  // The same with the right side keeps its side: the named key is released,
  // not pressed, so the new family is no inferred modifier.
  ok &= ExpectFlagsChanged("Left Command held before coalesced right change",
                           capturer, forwarded, kVK_Command, cmd | kLeftCmd,
                           {{0x5B, true}});
  ok &= ExpectFlagsChanged("Command up and Right Control down in one event",
                           capturer, forwarded, kVK_Command,
                           kCGEventFlagMaskControl | kRightCtrl,
                           {{0x5B, false}, {0xA3, true}});
  ok &= ExpectFlagsChanged("Right Control up", capturer, forwarded,
                           kVK_RightControl, 0, {{0xA3, false}});

  // A synthetic remapped event without side bits still acts as Command.
  ok &= ExpectFlagsChanged("Bare remapped key down", capturer, forwarded,
                           kVK_RightCommand, kCGEventFlagMaskControl,
                           {{0x5B, true}});
  ok &= ExpectFlagsChanged("Bare remapped key up with Shift held", capturer,
                           forwarded, kVK_RightCommand,
                           kCGEventFlagMaskShift | 0x02,
                           {{0x5B, false}, {0xA0, true}});
  ok &= ExpectFlagsChanged("Shift up after bare remap", capturer, forwarded,
                           kVK_Shift, 0, {{0xA0, false}});

  // Resynchronizing after the tap was disabled releases with the reported
  // code, and a press seen only through the resync reports its own key.
  auto expect_resync = [&](const char* name, CGEventFlags flags,
                           const KeyEvents& expected) {
    forwarded.clear();
    capturer.ForwardModifierEdges(flags, crossdesk::kMacModifierKeyUnknown);
    if (forwarded == expected) return true;
    std::cerr << name << ": unexpected key events\n";
    return false;
  };
  ok &= ExpectFlagsChanged("Remapped key down before tap pause", capturer,
                           forwarded, kVK_RightCommand, ctrl, {{0x5B, true}});
  ok &= expect_resync("Resync while still held", ctrl, {});
  ok &= expect_resync("Resync after release during pause", 0, {{0x5B, false}});
  ok &= expect_resync("Resync after press during pause", ctrl, {{0xA3, true}});
  ok &= ExpectFlagsChanged("Release after resync press", capturer, forwarded,
                           kVK_RightCommand, 0, {{0xA3, false}});

  // Reset drops a previous remap.
  ok &= ExpectFlagsChanged("Remapped key down before reset", capturer,
                           forwarded, kVK_RightCommand, ctrl, {{0x5B, true}});
  capturer.ReleaseCapturedKeys(0, 0);
  ok &= ExpectFlagsChanged("Right Control after reset", capturer, forwarded,
                           kVK_RightControl, ctrl, {{0xA3, true}});
  ok &= ExpectFlagsChanged("Right Control up after reset", capturer, forwarded,
                           kVK_RightControl, 0, {{0xA3, false}});

  // The fn key remapped to Command has no Command edge of its own; the
  // letter carries Command, here with the right-side bit. The inferred
  // modifier is reported as Left Command so the host's Right Command hotkeys
  // stay quiet.
  forwarded.clear();
  capturer.ForwardKey(kVK_ANSI_C, {0x43}, true, 10, cmd | kRightCmd);
  capturer.ForwardKey(kVK_ANSI_C, {0x43}, false, 11, cmd | kRightCmd);
  if (forwarded != KeyEvents{{0x5B, true}, {0x43, true}, {0x43, false}, {0x5B, false}}) {
    std::cerr << "Inferred Command on a letter did not report Left Command:";
    for (const auto& [code, down] : forwarded)
      std::cerr << " 0x" << std::hex << code << (down ? " down" : " up");
    std::cerr << '\n';
    ok = false;
  }
  // A real Right Command already held keeps its side.
  ok &= ExpectFlagsChanged("Right Command held for chord", capturer, forwarded,
                           kVK_RightCommand, cmd | kRightCmd, {{0x5C, true}});
  forwarded.clear();
  capturer.ForwardKey(kVK_ANSI_C, {0x43}, true, 12, cmd | kRightCmd);
  capturer.ForwardKey(kVK_ANSI_C, {0x43}, false, 13, cmd | kRightCmd);
  if (forwarded != KeyEvents{{0x43, true}, {0x43, false}}) {
    std::cerr << "Chord with a held Right Command changed modifiers\n";
    ok = false;
  }
  ok &= ExpectFlagsChanged("Right Command released after chord", capturer,
                           forwarded, kVK_RightCommand, 0, {{0x5C, false}});

  // The same inferred Command first seen on a Shift edge is Left Command too
  // (0x02 is the Left Shift side bit).
  ok &= ExpectFlagsChanged("Shift down beside an inferred Command", capturer,
                           forwarded, kVK_Shift, kCGEventFlagMaskShift | 0x02 | cmd | kRightCmd,
                           {{0xA0, true}, {0x5B, true}});
  ok &= ExpectFlagsChanged("Shift and inferred Command up", capturer, forwarded,
                           kVK_Shift, 0, {{0xA0, false}, {0x5B, false}});

  // Left Command pressed before capture started stays local: its release
  // is not swallowed because the other side is captured. The remote still
  // gets a defensive release for the key, which it never saw pressed.
  capturer.ReleaseCapturedKeys(cmd | kLeftCmd, 0);
  ok &= ExpectFlagsChanged("Right Command captured beside a local Left Command",
                           capturer, forwarded, kVK_RightCommand,
                           cmd | kLeftCmd | kRightCmd, {{0x5C, true}});
  ok &= ExpectFlagsChanged("Local Left Command released locally", capturer,
                           forwarded, kVK_Command, cmd | kRightCmd,
                           {{0x5B, false}}, true);
  ok &= ExpectFlagsChanged("Captured Right Command released", capturer,
                           forwarded, kVK_RightCommand, 0, {{0x5C, false}});

  if (ok) std::cout << "macOS keyboard capture: PASS\n";
  return ok ? 0 : 1;
}
