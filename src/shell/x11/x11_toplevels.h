#pragma once

#include "shell/wayland/wayland_toplevels.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <xcb/xcb.h>

class X11ShellBackend;

// Application windows of an EWMH window manager, fed into the shell's toplevel model (WaylandToplevels) so the
// active window title, taskbar, dock and window switcher work on X11. Event-driven: root PropertyNotify for
// _NET_CLIENT_LIST / _NET_ACTIVE_WINDOW, and per-window PropertyNotify (title, WM_CLASS, _NET_WM_STATE) and
// ConfigureNotify (monitor) on every listed client.
//
//  app id    WM_CLASS class (the instance when the class is empty)
//  title     _NET_WM_NAME, else WM_NAME
//  state     activated = _NET_ACTIVE_WINDOW; minimized / fullscreen from _NET_WM_STATE
//  output    the monitor containing the window centre (windows a dwm-like WM parks off-screen keep their last one)
//
// Actions: on VXWM builds with the _VXWM_CMD interface, activate (3) and close (6) go through it; elsewhere
// _NET_ACTIVE_WINDOW and _NET_CLOSE_WINDOW (or WM_DELETE_WINDOW) requests. Minimize needs _NET_WM_STATE_HIDDEN
// support in the WM (VXWM has none) and reports failure otherwise.
class X11Toplevels final : public ForeignToplevelActions {
public:
  X11Toplevels(X11ShellBackend& backend, WaylandToplevels& model);
  ~X11Toplevels() override;

  X11Toplevels(const X11Toplevels&) = delete;
  X11Toplevels& operator=(const X11Toplevels&) = delete;

  // ForeignToplevelActions
  void activate(zwlr_foreign_toplevel_handle_v1* handle) override;
  [[nodiscard]] bool minimize(zwlr_foreign_toplevel_handle_v1* handle) override;
  void close(zwlr_foreign_toplevel_handle_v1* handle) override;

  // The client window behind a handle, or XCB_WINDOW_NONE.
  [[nodiscard]] xcb_window_t windowFor(zwlr_foreign_toplevel_handle_v1* handle) const;

private:
  struct Client {
    xcb_window_t window = XCB_WINDOW_NONE;
    wl_output* output = nullptr;
  };

  void syncClientList();
  void syncActiveWindow();
  void refreshTitle(Client& client);
  void refreshAppId(Client& client);
  void refreshState(Client& client);
  void refreshOutput(Client& client);
  void onForeignWindowEvent(xcb_window_t window, std::uint8_t event, xcb_atom_t atom);
  [[nodiscard]] static zwlr_foreign_toplevel_handle_v1* handleOf(const Client& client);
  [[nodiscard]] Client* clientFor(zwlr_foreign_toplevel_handle_v1* handle) const;
  [[nodiscard]] bool vxwmCommands();

  X11ShellBackend& m_backend;
  WaylandToplevels& m_model;
  // Client objects double as identities (their addresses are the handles), so they are heap-allocated.
  std::unordered_map<xcb_window_t, std::unique_ptr<Client>> m_clients;
  xcb_window_t m_activeWindow = XCB_WINDOW_NONE;
  std::uint64_t m_rootListener = 0;
};
