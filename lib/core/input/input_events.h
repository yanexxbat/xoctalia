#pragma once

#include <cstdint>

struct wl_surface;

// Pointer and keyboard events in windowing-neutral form. The Wayland seat and the X11 backend both
// produce these; the scene's InputDispatcher consumes the values they carry.
struct PointerEvent {
  enum class Type : std::uint8_t { Enter, Leave, Motion, Button, Axis };
  Type type;
  std::uint32_t serial = 0;
  wl_surface* surface = nullptr; // Wayland only; X11 events route by window and leave it null
  double sx = 0.0;
  double sy = 0.0;
  std::uint32_t time = 0;
  std::uint32_t button = 0; // Linux BTN_* code
  bool pressed = false;
  std::uint32_t axis = 0;       // 0 = vertical, 1 = horizontal (wl_pointer.axis values)
  std::uint32_t axisSource = 0; // wl_pointer.axis_source values: 0 wheel, 1 finger, 2 continuous, 3 wheel tilt
  double axisValue = 0.0;
  std::int32_t axisDiscrete = 0;
  std::int32_t axisValue120 = 0;
  float axisLines = 0.0F;
  std::uint32_t axisGestureSerial = 0;
  bool touch = false;
};

struct KeyboardEvent {
  std::uint32_t sym = 0;       // XKB keysym
  std::uint32_t utf32 = 0;     // Unicode codepoint (0 for non-printable keys)
  std::uint32_t key = 0;       // raw Linux keycode
  std::uint32_t modifiers = 0; // KeyMod bitmask
  bool pressed = false;
  bool preedit = false; // dead key preview (composing in progress)
  bool repeat = false;  // synthesized by key repeat, not a fresh press
};
