#pragma once

#include "compositors/workspace_backend.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <xcb/xcb.h>

class X11ShellBackend;

// Workspaces of an X11 window manager, read from root window properties and updated on PropertyNotify (no polling).
//
//  vxwm  VXWM builds that export "_VXWM_MON_<x>_<y>" = "<selected> <occupied> <urgent> <floating> <cx> <cy> <focused>"
//        per monitor (tag bitmasks). Tags are per monitor and named by _NET_DESKTOP_NAMES. Switching uses the same
//        build's _VXWM_CMD client message (command 1 = workspace N, N 0-9: 0-4 on the first landscape monitor, 5-9 on
//        the other), which only reaches the first five tags.
//  ewmh  Any EWMH window manager: global desktops from _NET_NUMBER_OF_DESKTOPS / _NET_CURRENT_DESKTOP /
//        _NET_DESKTOP_NAMES, switched with a _NET_CURRENT_DESKTOP request. Occupancy is unknown.
//
// Upstream VXWM publishes the EWMH properties but ignores _NET_CURRENT_DESKTOP requests, so on it workspaces are
// shown but cannot be switched until it gains a shell IPC (docs/x11-port/REPORT.md, section 5.3).
class X11WorkspaceBackend final : public WorkspaceBackend {
public:
  explicit X11WorkspaceBackend(X11ShellBackend& backend);
  ~X11WorkspaceBackend() override;

  X11WorkspaceBackend(const X11WorkspaceBackend&) = delete;
  X11WorkspaceBackend& operator=(const X11WorkspaceBackend&) = delete;

  [[nodiscard]] const char* backendName() const override { return m_vxwm ? "x11-vxwm" : "x11-ewmh"; }
  [[nodiscard]] bool isAvailable() const noexcept override { return m_available; }
  void setChangeCallback(ChangeCallback callback) override { m_changeCallback = std::move(callback); }
  void activate(const std::string& id) override;
  void activateForOutput(wl_output* output, const std::string& id) override;
  void activateForOutput(wl_output* output, const Workspace& workspace) override;
  [[nodiscard]] std::vector<Workspace> all() const override;
  [[nodiscard]] std::vector<Workspace> forOutput(wl_output* output) const override;
  void cleanup() override;

private:
  struct MonitorTags {
    std::uint32_t selected = 0;
    std::uint32_t occupied = 0;
    std::uint32_t urgent = 0;
    bool focused = false;

    bool operator==(const MonitorTags&) const = default;
  };

  // Re-reads the properties; returns true when anything visible changed.
  bool refresh();
  [[nodiscard]] bool isWatchedAtom(xcb_atom_t atom);
  [[nodiscard]] std::vector<Workspace> workspacesFor(std::uint32_t monitorId) const;
  [[nodiscard]] std::uint32_t focusedMonitor() const;
  void sendRootMessage(xcb_atom_t type, std::uint32_t data0, std::uint32_t data1);
  [[nodiscard]] static std::optional<std::uint32_t> parseIndex(const std::string& id);

  X11ShellBackend& m_backend;
  std::uint64_t m_listener = 0;
  bool m_available = false;
  bool m_vxwm = false;
  std::vector<std::string> m_names;
  std::uint32_t m_desktopCount = 0;
  std::uint32_t m_currentDesktop = 0;
  std::unordered_map<std::uint32_t, MonitorTags> m_tags; // by X11Monitor::id
  ChangeCallback m_changeCallback;
};
