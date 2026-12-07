#pragma once

#include <cstdint>
#include <functional>

struct wl_display;
struct wl_surface;

// Windowing-system handles the renderer needs to create its EGL display and window surfaces.
// The renderer never includes Wayland or X11 headers: it only forwards these handles to EGL.
enum class NativePlatform : std::uint8_t {
  Wayland,
  X11,
};

struct NativeDisplayHandle {
  NativePlatform platform = NativePlatform::Wayland;
  wl_display* wlDisplay = nullptr;
  // Xlib Display* (EGL_PLATFORM_X11_KHR takes the Xlib display, not the XCB connection).
  void* x11Display = nullptr;
  int x11Screen = 0;
  // X11 only: accepts an EGLConfig by its native visual id. The X11 backend uses it to choose a
  // 32-bit ARGB visual so translucent windows composite correctly. Empty = first matching config.
  std::function<bool(std::uint32_t visualId)> acceptX11Visual;

  static NativeDisplayHandle wayland(wl_display* display) {
    return {.platform = NativePlatform::Wayland, .wlDisplay = display};
  }
};

struct NativeWindowHandle {
  NativePlatform platform = NativePlatform::Wayland;
  wl_surface* wlSurface = nullptr;
  std::uint32_t x11Window = 0;

  static NativeWindowHandle wayland(wl_surface* surface) {
    return {.platform = NativePlatform::Wayland, .wlSurface = surface};
  }
  static NativeWindowHandle x11(std::uint32_t window) { return {.platform = NativePlatform::X11, .x11Window = window}; }

  [[nodiscard]] bool valid() const noexcept {
    return platform == NativePlatform::Wayland ? wlSurface != nullptr : x11Window != 0;
  }
};
