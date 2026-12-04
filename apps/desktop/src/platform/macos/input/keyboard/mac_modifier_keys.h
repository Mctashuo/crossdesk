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
  void Reset(CGEventFlags flags) { pressed_ = Resolve(0, flags, kMacModifierKeyUnknown); }

  // Applies the flags of a flags-changed event and reports the changed keys,
  // releases first so a remote chord never briefly holds both states.
  Edges Apply(CGEventFlags flags, CGKeyCode key_code) {
    const uint8_t next = Resolve(pressed_, flags, key_code);
    Edges edges;
    for (bool is_down : {false, true}) {
      for (int i = 0; i < 8; ++i) {
        const uint8_t bit = 1u << i;
        if (((pressed_ ^ next) & bit) && ((next & bit) != 0) == is_down)
          edges.items[edges.count++] = {kKeys[i].vk_code, is_down};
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

  uint8_t pressed_ = 0;
};

}  // namespace crossdesk

#endif
