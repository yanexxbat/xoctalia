#include "shell/x11/x11_toplevel_surface.h"

#include "core/deferred_call.h"
#include "core/input/input_events.h"
#include "shell/x11/x11_shell_backend.h"

#include <optional>
#include <utility>

namespace {

  X11SurfaceConfig toplevelConfig() {
    return X11SurfaceConfig{
        .role = X11SurfaceRole::Normal,
        .name = "noctalia-settings",
        .wmClass = "noctalia",
        .keyboard = X11Keyboard::None, // the window manager gives managed windows focus
    };
  }

  // Linux BTN_* code to X button number.
  std::uint32_t xButtonFor(std::uint32_t linuxButton) {
    switch (linuxButton) {
    case 0x111: // BTN_RIGHT
      return 3;
    case 0x112: // BTN_MIDDLE
      return 2;
    default:
      return 1;
    }
  }

} // namespace

X11ToplevelSurface::X11ToplevelSurface(X11ShellBackend& backend)
    : m_backend(backend), m_surface(backend.connection(), toplevelConfig()) {
  m_surface.setPointerEventCallback([this](const PointerEvent& event) {
    if (event.type == PointerEvent::Type::Button && event.pressed) {
      m_lastButton = xButtonFor(event.button);
    }
    m_backend.onSurfacePointer(*this, event);
  });
  m_surface.setKeyboardEventCallback([this](const KeyboardEvent& event) { m_backend.onSurfaceKey(*this, event); });
  m_surface.setFocusCallback([this](bool focused) { m_backend.onSurfaceFocus(*this, focused); });
  m_surface.setConfigureCallback([this](std::uint32_t width, std::uint32_t height) {
    if (m_configureCallback) {
      m_configureCallback(width, height);
    }
  });
  // The owner destroys the window from the closed callback, so never call it from inside an X event handler.
  m_surface.setCloseRequestCallback([this] { notifyClosed(); });
  m_surface.setClosedCallback([this] { notifyClosed(); });
  m_backend.registerSurface(*this);
}

X11ToplevelSurface::~X11ToplevelSurface() { m_backend.unregisterSurface(*this); }

bool X11ToplevelSurface::initialize(wl_output* output, const ToplevelSurfaceConfig& config) {
  std::optional<std::uint32_t> monitorId = m_backend.monitorFor(output);
  if (!monitorId.has_value()) {
    const X11Monitor* primary = m_backend.connection().primaryMonitor();
    if (primary == nullptr) {
      return false;
    }
    monitorId = primary->id;
  }
  m_surface.setTitle(config.title);
  m_surface.setWmClass(config.appId.empty() ? "noctalia" : config.appId);
  m_surface.requestSize(config.width, config.height);
  m_surface.setMinSize(config.minWidth, config.minHeight);
  m_output = m_backend.outputFor(*monitorId);
  m_backend.attachSurfaceToOutput(*this, m_output);
  if (!m_surface.initialize(*monitorId)) {
    return false;
  }
  if (m_outputChangedCallback) {
    m_outputChangedCallback(m_output);
  }
  return true;
}

void X11ToplevelSurface::beginMove(std::uint32_t /*serial*/) { m_surface.beginMove(m_lastButton); }

void X11ToplevelSurface::notifyClosed() {
  DeferredCall::callLater([this, alive = std::weak_ptr<int>(m_alive)] {
    if (!alive.expired() && m_closedCallback) {
      m_closedCallback();
    }
  });
}

wl_surface* X11ToplevelSurface::wlSurface() const noexcept {
  return reinterpret_cast<wl_surface*>(const_cast<std::byte*>(&m_identity));
}

xdg_surface* X11ToplevelSurface::xdgSurface() const noexcept {
  return reinterpret_cast<xdg_surface*>(const_cast<std::byte*>(&m_xdgIdentity));
}
