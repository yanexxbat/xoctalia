#pragma once

#include <cstdlib>
#include <string>
#include <string_view>

// Name of the display session the shell serves, for per-session socket and lock file names: WAYLAND_DISPLAY when
// set (also on Wayland sessions that run Xwayland), otherwise "x11-<number>" from DISPLAY (":1.0" -> "x11-1"), and
// "wayland-0" when neither is set (the historical default). `required` callers get an empty string instead of the
// default when neither variable is set.
inline std::string sessionDisplayName(bool required = false) {
  if (const char* wayland = std::getenv("WAYLAND_DISPLAY"); wayland != nullptr && wayland[0] != '\0') {
    return wayland;
  }
  if (const char* x11 = std::getenv("DISPLAY"); x11 != nullptr && x11[0] != '\0') {
    std::string_view display(x11);
    if (const auto colon = display.rfind(':'); colon != std::string_view::npos) {
      display = display.substr(colon + 1);
    }
    if (const auto dot = display.find('.'); dot != std::string_view::npos) {
      display = display.substr(0, dot);
    }
    std::string name = "x11-";
    for (const char c : display) {
      name.push_back((c >= '0' && c <= '9') ? c : '_');
    }
    return name;
  }
  return required ? std::string{} : std::string("wayland-0");
}
