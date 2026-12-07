#include "shell/x11/x11_layer_surface.h"

#include "core/input/input_events.h"
#include "shell/x11/x11_shell_backend.h"

#include <optional>
#include <utility>

namespace {

  X11SurfaceRole roleFor(LayerShellLayer layer, std::int32_t exclusiveZone) {
    switch (layer) {
    case LayerShellLayer::Background:
    case LayerShellLayer::Bottom:
      return X11SurfaceRole::Desktop;
    case LayerShellLayer::Top:
      return exclusiveZone > 0 ? X11SurfaceRole::Dock : X11SurfaceRole::Overlay;
    case LayerShellLayer::Overlay:
      return X11SurfaceRole::Overlay;
    }
    return X11SurfaceRole::Overlay;
  }

  X11Keyboard keyboardFor(LayerShellKeyboard mode) {
    switch (mode) {
    case LayerShellKeyboard::None:
      return X11Keyboard::None;
    case LayerShellKeyboard::Exclusive:
      return X11Keyboard::Exclusive;
    case LayerShellKeyboard::OnDemand:
      return X11Keyboard::OnDemand;
    }
    return X11Keyboard::None;
  }

} // namespace

X11SurfaceConfig X11LayerSurface::toX11Config(const LayerSurfaceConfig& config) {
  return X11SurfaceConfig{
      .role = roleFor(config.layer, config.exclusiveZone),
      .name = config.nameSpace,
      .wmClass = "noctalia",
      .anchor = config.anchor,
      .width = config.width,
      .height = config.height,
      .exclusiveZone = config.exclusiveZone,
      .marginTop = config.marginTop,
      .marginRight = config.marginRight,
      .marginBottom = config.marginBottom,
      .marginLeft = config.marginLeft,
      .keyboard = keyboardFor(config.keyboard),
  };
}

X11LayerSurface::X11LayerSurface(X11ShellBackend& backend, LayerSurfaceConfig config)
    : m_backend(backend), m_config(std::move(config)), m_surface(backend.connection(), toX11Config(m_config)) {
  m_surface.setPointerEventCallback([this](const PointerEvent& event) { m_backend.onSurfacePointer(*this, event); });
  m_surface.setKeyboardEventCallback([this](const KeyboardEvent& event) { m_backend.onSurfaceKey(*this, event); });
  m_surface.setFocusCallback([this](bool focused) { m_backend.onSurfaceFocus(*this, focused); });
  m_surface.setConfigureCallback([this](std::uint32_t width, std::uint32_t height) {
    if (m_configureCallback) {
      m_configureCallback(width, height);
    }
  });
  m_surface.setClosedCallback([this] {
    if (m_closedCallback) {
      m_closedCallback();
    }
  });
  m_backend.registerSurface(*this);
}

X11LayerSurface::~X11LayerSurface() { m_backend.unregisterSurface(*this); }

bool X11LayerSurface::initialize(wl_output* output) {
  std::optional<std::uint32_t> monitorId = m_backend.monitorFor(output);
  if (!monitorId.has_value()) {
    const X11Monitor* primary = m_backend.connection().primaryMonitor();
    if (primary == nullptr) {
      return false;
    }
    monitorId = primary->id;
  }
  m_output = m_backend.outputFor(*monitorId);
  m_backend.attachSurfaceToOutput(*this, m_output);
  if (!m_surface.initialize(*monitorId)) {
    return false;
  }
  if (m_config.layer == LayerShellLayer::Bottom) {
    // Both Background and Bottom map to the Desktop role; keep Bottom (desktop widgets) above the wallpaper.
    if (X11LayerSurface* background = m_backend.backgroundSurfaceFor(*monitorId); background != nullptr) {
      m_surface.setStackAboveSibling(background->x11Surface().window());
    }
  }
  return true;
}

zwlr_layer_surface_v1* X11LayerSurface::layerSurface() const noexcept {
  return reinterpret_cast<zwlr_layer_surface_v1*>(const_cast<std::byte*>(&m_layerIdentity));
}

wl_surface* X11LayerSurface::wlSurface() const noexcept {
  return reinterpret_cast<wl_surface*>(const_cast<std::byte*>(&m_identity));
}

void X11LayerSurface::setConfigureCallback(ConfigureCallback callback) { m_configureCallback = std::move(callback); }

void X11LayerSurface::setPrepareFrameCallback(PrepareFrameCallback callback) {
  m_surface.setPrepareFrameCallback(std::move(callback));
}

void X11LayerSurface::setUpdateCallback(UpdateCallback callback) { m_surface.setUpdateCallback(std::move(callback)); }

void X11LayerSurface::setFrameTickCallback(FrameTickCallback callback) {
  m_surface.setFrameTickCallback(std::move(callback));
}

void X11LayerSurface::setClosedCallback(std::function<void()> callback) { m_closedCallback = std::move(callback); }

void X11LayerSurface::requestSize(std::uint32_t width, std::uint32_t height) {
  m_config.width = width;
  m_config.height = height;
  m_surface.requestSize(width, height);
}

void X11LayerSurface::setAnchorAndSize(std::uint32_t anchor, std::uint32_t width, std::uint32_t height) {
  m_config.anchor = anchor;
  m_config.width = width;
  m_config.height = height;
  m_surface.setAnchorAndSize(anchor, width, height);
}

void X11LayerSurface::setLayer(LayerShellLayer layer) {
  m_config.layer = layer;
  // A managed dock keeps its role (and strut); override-redirect surfaces restack.
  (void)m_surface.setRole(roleFor(layer, m_config.exclusiveZone));
}

void X11LayerSurface::setMargins(std::int32_t top, std::int32_t right, std::int32_t bottom, std::int32_t left) {
  m_config.marginTop = top;
  m_config.marginRight = right;
  m_config.marginBottom = bottom;
  m_config.marginLeft = left;
  m_surface.setMargins(top, right, bottom, left);
}

void X11LayerSurface::setExclusiveZone(std::int32_t exclusiveZone) {
  m_config.exclusiveZone = exclusiveZone;
  m_surface.setExclusiveZone(exclusiveZone);
}

void X11LayerSurface::setKeyboardInteractivity(LayerShellKeyboard mode) {
  m_config.keyboard = mode;
  m_surface.setKeyboardInteractivity(keyboardFor(mode));
  m_backend.refreshOutsideClickWatch();
}
