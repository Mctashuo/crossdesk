/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MAC_MODIFIER_KEYS_H_
#define _MAC_MODIFIER_KEYS_H_

#include "../macos_modifier_keys.h"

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
    CGKeyCode physical;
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
    for (int i = 0; i < 8; ++i) reported_vk_[i] = Side(i).vk;
  }

  // Applies the flags of a flags-changed event and reports the changed keys,
  // releases first so a remote chord never briefly holds both states.
  Edges Apply(CGEventFlags flags, CGKeyCode key_code) {
    const uint8_t next = Resolve(pressed_, flags, key_code);
    const uint8_t pressed_now = next & ~pressed_;
    const int named = KeyIndex(key_code);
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
          // The keycode's family is the modifier the user expects the remote
          // to receive, so the press and its later release both use it. Its
          // side is an artifact of the remap chain: report the left key, so
          // the host does not trigger right-side-only hotkeys (e.g. a Right
          // Command dictation toggle) now that injected events carry sides.
          // Only a lone press qualifies, and the named key must be up before
          // and after: otherwise the event moved that key itself.
          reported_vk_[i] = Side(i).vk;
          if (named >= 0 && FamilyOf(named) != FamilyOf(i)) {
            if (pressed_now == bit && (pressed_ & ~next) == 0 &&
                ((pressed_ | next) & (1u << named)) == 0)
              reported_vk_[i] = Side(FamilyOf(named) * 2).vk;
            else if (((pressed_ ^ next) & (1u << named)) &&
                     !(pressed_ & FamilyMask(FamilyOf(i))))
              // The family appeared on another modifier's own edge (e.g. fn
              // remapped to Command, first seen when Shift goes down), so
              // its side bits describe the remap: report its left key.
              reported_vk_[i] = Side(FamilyOf(i) * 2).vk;
          }
        }
        edges.items[edges.count++] = {Side(i).key, reported_vk_[i], is_down};
      }
    }
    pressed_ = next;
    return edges;
  }

  CGEventFlags PressedSides() const {
    CGEventFlags sides = 0;
    for (int i = 0; i < 8; ++i)
      if (pressed_ & (1u << i)) sides |= Side(i).mask;
    return sides;
  }

  // The process-local release observer may see an up missed by the session tap.
  void Forget(CGKeyCode key) {
    const int i = KeyIndex(key);
    if (i >= 0) pressed_ &= ~(1u << i);
  }

 private:
  static constexpr const MacModifierSide& Side(int index) {
    return kMacModifierPairs[index / 2].sides[index % 2];
  }

  static uint8_t Resolve(uint8_t current, CGEventFlags flags, CGKeyCode key_code) {
    uint8_t next = 0;
    for (int i = 0; i < 4; ++i) {
      const auto& family = kMacModifierPairs[i];
      const uint8_t left = 1u << (2 * i), right = 1u << (2 * i + 1);
      if (!(flags & family.aggregate)) continue;
      const auto left_mask = family.sides[0].mask, right_mask = family.sides[1].mask;
      if (flags & (left_mask | right_mask)) {
        // Hardware and well-behaved remappers report which side is down.
        if (flags & left_mask) next |= left;
        if (flags & right_mask) next |= right;
      } else if (current & (left | right)) {
        // A synthetic event without side bits cannot tell which side moved;
        // keep the sides already held until the family is released.
        next |= current & (left | right);
      } else {
        next |= key_code == family.sides[1].key ? right : left;
      }
    }
    return next;
  }

  static int KeyIndex(CGKeyCode key_code) {
    for (int i = 0; i < 8; ++i)
      if (Side(i).key == key_code) return i;
    return -1;
  }
  static int FamilyOf(int key_index) { return key_index / 2; }
  static uint8_t FamilyMask(int family) { return 3u << (2 * family); }
  uint8_t pressed_ = 0;
  // The code each held key was reported with, so its release always matches.
  int reported_vk_[8] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0x5B, 0x5C};
};

}  // namespace crossdesk

#endif
