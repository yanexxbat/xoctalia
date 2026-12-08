#pragma once

struct wl_surface;
class X11Surface;

// A shell window the X11 backend routes input and outside clicks for: layer surfaces and popups.
class X11ShellWindow {
public:
  virtual ~X11ShellWindow() = default;

  // Identity used by shell code (an opaque key, see ForeignDisplaySource).
  [[nodiscard]] virtual wl_surface* wlSurface() const noexcept = 0;
  [[nodiscard]] virtual X11Surface& x11Surface() noexcept = 0;
  // Panels (keyboard-interactive layer surfaces) and grabbing popups need to learn about clicks outside them.
  [[nodiscard]] virtual bool watchesOutsideClicks() const noexcept = 0;
  [[nodiscard]] virtual bool isGrabbingPopup() const noexcept { return false; }
  [[nodiscard]] virtual bool isLockSurface() const noexcept { return false; }
  // Grabbing popups: a click landed outside every popup (xdg_popup.popup_done on Wayland).
  virtual void dismissFromOutside() {}
};
