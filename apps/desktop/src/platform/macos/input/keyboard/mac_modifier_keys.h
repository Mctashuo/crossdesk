/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MAC_MODIFIER_KEYS_H_
#define _MAC_MODIFIER_KEYS_H_

#include <Carbon/Carbon.h>

#include <cstdint>
#include <initializer_list>

namespace crossdesk {

// A flags change whose keycode names no modifier, e.g. a resynchronization.
inline constexpr CGKeyCode kMacModifierKeyUnknown = 0xFFFF;

// Tracks the eight physical modifier keys separately. Every edge is reported
// with the key's own virtual-key code, so a press of one side can never be
// paired with a release of the other side.
class MacModifierKeys {
 public:
  struct Edge {
    int vk_code;
    bool is_down;
  };
  // At most every key of every family changes at once.
  struct Edges {
    Edge items[8];
    int count = 0;
  };

  // Adopts the current state without reporting edges, e.g. when capture
  // starts while a modifier is already held.
  void Reset(CGEventFlags flags) {
    pressed_ = Resolve(0, flags, kMacModifierKeyUnknown);
    for (int i = 0; i < 8; ++i) reported_vk_[i] = kKeys[i].vk_code;
  }

  // Applies the flags of a flags-changed event and reports the changed keys,
  // releases first so a remote chord never briefly holds both states.
  Edges Apply(CGEventFlags flags, CGKeyCode key_code) {
    const uint8_t next = Resolve(pressed_, flags, key_code);
    const uint8_t pressed_now = next & ~pressed_;
    const int named = KeyIndex(key_code);
    // Keys reported as down on the remote host, updated edge by edge.
    uint8_t held = pressed_;
    Edges edges;
    for (bool is_down : {false, true}) {
      for (int i = 0; i < 8; ++i) {
        const uint8_t bit = 1u << i;
        if (!((pressed_ ^ next) & bit) || ((next & bit) != 0) != is_down)
          continue;
        if (is_down) {
          // macOS modifier remapping can deliver a press whose keycode names
          // a key of another family than its flags, e.g. Caps Lock mapped to
          // Control arrives as the Right Command keycode with Control flags.
          // The keycode is the key the user expects the remote to receive, so
          // the press and its later release both use it. Only a lone press
          // qualifies, and the named key must be up before and after:
          // otherwise the event moved that key itself.
          reported_vk_[i] = kKeys[i].vk_code;
          if (pressed_now == bit && (pressed_ & ~next) == 0 && named >= 0 &&
              FamilyOf(named) != FamilyOf(i) &&
              ((pressed_ | next) & (1u << named)) == 0)
            reported_vk_[i] = kKeys[named].vk_code;
        }
        // A remapped key can share its code with the real key. The remote
        // sees one press until the last of them is released.
        held = is_down ? held | bit : held & ~bit;
        if (!HeldElsewhere(held, i)) edges.items[edges.count++] = {reported_vk_[i], is_down};
      }
    }
    pressed_ = next;
    return edges;
  }

 private:
  struct Key {
    CGKeyCode key_code;
    int vk_code;
    uint64_t device_mask;  // NX_DEVICE*KEYMASK from IOLLEvent.h
  };
  struct Family {
    CGEventFlags generic_mask;
    int left;   // index into kKeys
    int right;  // index into kKeys
  };

  static constexpr Key kKeys[8] = {
      {kVK_Shift, 0xA0, 0x00000002},         {kVK_RightShift, 0xA1, 0x00000004},
      {kVK_Control, 0xA2, 0x00000001},       {kVK_RightControl, 0xA3, 0x00002000},
      {kVK_Option, 0xA4, 0x00000020},        {kVK_RightOption, 0xA5, 0x00000040},
      {kVK_Command, 0x5B, 0x00000008},       {kVK_RightCommand, 0x5C, 0x00000010},
  };
  static constexpr Family kFamilies[4] = {
      {kCGEventFlagMaskShift, 0, 1},
      {kCGEventFlagMaskControl, 2, 3},
      {kCGEventFlagMaskAlternate, 4, 5},
      {kCGEventFlagMaskCommand, 6, 7},
  };

  static uint8_t Resolve(uint8_t current, CGEventFlags flags, CGKeyCode key_code) {
    uint8_t next = 0;
    for (const auto& family : kFamilies) {
      const uint8_t left = 1u << family.left, right = 1u << family.right;
      if ((flags & family.generic_mask) == 0) continue;  // whole family is up
      const uint64_t left_mask = kKeys[family.left].device_mask;
      const uint64_t right_mask = kKeys[family.right].device_mask;
      if (flags & (left_mask | right_mask)) {
        // Hardware and well-behaved remappers report which side is down.
        if (flags & left_mask) next |= left;
        if (flags & right_mask) next |= right;
      } else if (current & (left | right)) {
        // A synthetic event without side bits cannot tell which side moved;
        // keep the sides already held until the family is released.
        next |= current & (left | right);
      } else {
        next |= key_code == kKeys[family.right].key_code ? right : left;
      }
    }
    return next;
  }

  static int KeyIndex(CGKeyCode key_code) {
    for (int i = 0; i < 8; ++i)
      if (kKeys[i].key_code == key_code) return i;
    return -1;
  }
  static int FamilyOf(int key_index) { return key_index / 2; }
  bool HeldElsewhere(uint8_t held, int key_index) const {
    for (int j = 0; j < 8; ++j)
      if (j != key_index && (held & (1u << j)) &&
          reported_vk_[j] == reported_vk_[key_index])
        return true;
    return false;
  }

  uint8_t pressed_ = 0;
  // The code each held key was reported with, so its release always matches.
  int reported_vk_[8] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0x5B, 0x5C};
};

}  // namespace crossdesk

#endif
