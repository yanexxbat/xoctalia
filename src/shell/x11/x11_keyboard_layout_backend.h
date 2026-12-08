#pragma once

#include "compositors/keyboard_backend.h"
#include "shell/x11/x11_shell_backend.h"

#include <utility>

// Keyboard layouts on X11: the XKB groups of the core keyboard. Cycling locks the next group, like a
// grp:alt_shift_toggle-style switch would.
class X11KeyboardLayoutBackend final : public KeyboardLayoutBackend {
public:
  explicit X11KeyboardLayoutBackend(X11ShellBackend& backend) : m_backend(backend) {}

  [[nodiscard]] bool isAvailable() const noexcept override { return m_backend.connection().extensions().xkb; }
  [[nodiscard]] bool cycleLayout() const override { return m_backend.connection().cycleKeyboardLayout(); }
  [[nodiscard]] std::optional<KeyboardLayoutState> layoutState() const override {
    KeyboardLayoutState state;
    state.names = m_backend.connection().keyboardLayoutNames();
    state.currentIndex = m_backend.connection().currentKeyboardLayoutIndex();
    if (state.names.empty()) {
      return std::nullopt;
    }
    return state;
  }
  [[nodiscard]] std::optional<std::string> currentLayoutName() const override {
    std::string name = m_backend.connection().currentKeyboardLayoutName();
    return name.empty() ? std::nullopt : std::optional<std::string>(std::move(name));
  }
  // NOLINTNEXTLINE(performance-unnecessary-value-param)
  void setChangeCallback(ChangeCallback callback) override { m_backend.setLayoutChangeListener(std::move(callback)); }

private:
  X11ShellBackend& m_backend;
};
