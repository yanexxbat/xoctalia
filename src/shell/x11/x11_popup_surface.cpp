#include "shell/x11/x11_popup_surface.h"

#include "core/input/input_events.h"
#include "core/log.h"
#include "shell/x11/x11_layer_surface.h"
#include "shell/x11/x11_shell_backend.h"
#include "shell/x11/x11_toplevel_surface.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

  constexpr Logger kLog("x11-popup");

  // xdg_positioner.anchor / gravity values.
  enum : std::uint32_t {
    kNone = 0,
    kTop = 1,
    kBottom = 2,
    kLeft = 3,
    kRight = 4,
    kTopLeft = 5,
    kBottomLeft = 6,
    kTopRight = 7,
    kBottomRight = 8,
  };

  // xdg_positioner.constraint_adjustment bits.
  constexpr std::uint32_t kSlideX = 1;
  constexpr std::uint32_t kSlideY = 2;
  constexpr std::uint32_t kFlipX = 4;
  constexpr std::uint32_t kFlipY = 8;

  bool hasLeft(std::uint32_t edge) { return edge == kLeft || edge == kTopLeft || edge == kBottomLeft; }
  bool hasRight(std::uint32_t edge) { return edge == kRight || edge == kTopRight || edge == kBottomRight; }
  bool hasTop(std::uint32_t edge) { return edge == kTop || edge == kTopLeft || edge == kTopRight; }
  bool hasBottom(std::uint32_t edge) { return edge == kBottom || edge == kBottomLeft || edge == kBottomRight; }

  std::uint32_t flipX(std::uint32_t edge) {
    switch (edge) {
    case kLeft:
      return kRight;
    case kRight:
      return kLeft;
    case kTopLeft:
      return kTopRight;
    case kTopRight:
      return kTopLeft;
    case kBottomLeft:
      return kBottomRight;
    case kBottomRight:
      return kBottomLeft;
    default:
      return edge;
    }
  }

  std::uint32_t flipY(std::uint32_t edge) {
    switch (edge) {
    case kTop:
      return kBottom;
    case kBottom:
      return kTop;
    case kTopLeft:
      return kBottomLeft;
    case kBottomLeft:
      return kTopLeft;
    case kTopRight:
      return kBottomRight;
    case kBottomRight:
      return kTopRight;
    default:
      return edge;
    }
  }

  struct Rect {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
  };

  // Popup rectangle in parent-local logical coordinates for one anchor/gravity/offset choice.
  Rect positionFor(
      const PopupSurfaceConfig& c, std::uint32_t anchor, std::uint32_t gravity, std::int32_t offsetX,
      std::int32_t offsetY
  ) {
    std::int32_t px = c.anchorX + c.anchorWidth / 2;
    std::int32_t py = c.anchorY + c.anchorHeight / 2;
    if (hasLeft(anchor)) {
      px = c.anchorX;
    } else if (hasRight(anchor)) {
      px = c.anchorX + c.anchorWidth;
    }
    if (hasTop(anchor)) {
      py = c.anchorY;
    } else if (hasBottom(anchor)) {
      py = c.anchorY + c.anchorHeight;
    }
    const auto w = static_cast<std::int32_t>(c.width);
    const auto h = static_cast<std::int32_t>(c.height);
    std::int32_t x = px - w / 2;
    std::int32_t y = py - h / 2;
    if (hasLeft(gravity)) {
      x = px - w;
    } else if (hasRight(gravity)) {
      x = px;
    }
    if (hasTop(gravity)) {
      y = py - h;
    } else if (hasBottom(gravity)) {
      y = py;
    }
    return {.x = x + offsetX, .y = y + offsetY, .width = w, .height = h};
  }

} // namespace

X11PopupSurface::X11PopupSurface(X11ShellBackend& backend)
    : m_backend(backend),
      m_surface(
          backend.connection(),
          X11SurfaceConfig{.role = X11SurfaceRole::Popup, .name = "noctalia-popup", .wmClass = "noctalia"}
      ) {
  m_surface.setPointerEventCallback([this](const PointerEvent& event) { m_backend.onSurfacePointer(*this, event); });
  m_surface.setKeyboardEventCallback([this](const KeyboardEvent& event) { m_backend.onSurfaceKey(*this, event); });
  m_surface.setFocusCallback([this](bool focused) { m_backend.onSurfaceFocus(*this, focused); });
}

X11PopupSurface::~X11PopupSurface() {
  if (m_registered) {
    m_backend.unregisterSurface(*this);
  }
}

wl_surface* X11PopupSurface::wlSurface() const noexcept {
  return reinterpret_cast<wl_surface*>(const_cast<std::byte*>(&m_identity));
}

xdg_surface* X11PopupSurface::xdgSurface() const noexcept {
  return reinterpret_cast<xdg_surface*>(const_cast<std::byte*>(&m_xdgIdentity));
}

bool X11PopupSurface::initialize(
    const PopupParentAttach& attachToParent, wl_output* output, PopupSurfaceConfig config
) {
  const auto* attach = attachToParent.target<LayerSurfacePopupAttach>();
  if (attach == nullptr || m_backend.layerSurfaceFor(attach->layerSurface) == nullptr) {
    kLog.warn("popup skipped: its parent is not an X11 shell surface");
    return false;
  }
  m_parentLayer = attach->layerSurface;
  return start(output, config);
}

bool X11PopupSurface::initializeAsChild(xdg_surface* parentXdgSurface, wl_output* output, PopupSurfaceConfig config) {
  if (m_backend.popupFor(parentXdgSurface) != nullptr) {
    m_parentPopup = parentXdgSurface;
  } else if (m_backend.toplevelFor(parentXdgSurface) != nullptr) {
    m_parentToplevel = parentXdgSurface;
  } else {
    kLog.warn("popup skipped: its parent is not an X11 shell window");
    return false;
  }
  return start(output, config);
}

std::optional<X11PopupSurface::ParentFrame> X11PopupSurface::parentFrame() const {
  if (m_parentLayer != nullptr) {
    if (X11LayerSurface* layer = m_backend.layerSurfaceFor(m_parentLayer); layer != nullptr) {
      const X11Surface& window = layer->x11Surface();
      return ParentFrame{.rootX = window.rootX(), .rootY = window.rootY(), .monitorId = window.monitorId()};
    }
  }
  if (m_parentPopup != nullptr) {
    if (X11PopupSurface* popup = m_backend.popupFor(m_parentPopup); popup != nullptr) {
      const X11Surface& window = popup->m_surface;
      return ParentFrame{.rootX = window.rootX(), .rootY = window.rootY(), .monitorId = window.monitorId()};
    }
  }
  if (m_parentToplevel != nullptr) {
    if (X11ToplevelSurface* toplevel = m_backend.toplevelFor(m_parentToplevel); toplevel != nullptr) {
      const X11Surface& window = toplevel->x11Surface();
      const auto [rootX, rootY] = window.queryRootPosition();
      const X11Monitor* monitor = m_backend.connection().monitorAt(rootX, rootY);
      return ParentFrame{
          .rootX = rootX, .rootY = rootY, .monitorId = monitor != nullptr ? monitor->id : window.monitorId()
      };
    }
  }
  return std::nullopt;
}

bool X11PopupSurface::start(wl_output* output, const PopupSurfaceConfig& config) {
  m_config = config;
  m_config.anchorWidth = std::max(m_config.anchorWidth, 1);
  m_config.anchorHeight = std::max(m_config.anchorHeight, 1);
  m_config.width = std::max(m_config.width, 1U);
  m_config.height = std::max(m_config.height, 1U);

  const std::optional<ParentFrame> parent = parentFrame();
  if (!parent.has_value() || !place()) {
    return false;
  }
  m_surface.setKeyboardInteractivity(m_config.grab ? X11Keyboard::Exclusive : X11Keyboard::None);
  m_backend.registerSurface(*this);
  m_registered = true;
  m_backend.attachSurfaceToOutput(*this, output != nullptr ? output : m_backend.outputFor(parent->monitorId));
  if (!m_surface.initialize(parent->monitorId)) {
    m_backend.unregisterSurface(*this);
    m_registered = false;
    return false;
  }
  return true;
}

bool X11PopupSurface::place() {
  const std::optional<ParentFrame> parent = parentFrame();
  if (!parent.has_value()) {
    return false;
  }
  const X11Connection& x11 = m_backend.connection();
  const float scale = x11.uiScale() > 0.0F ? x11.uiScale() : 1.0F;
  const X11Monitor* monitor = x11.findMonitor(parent->monitorId);

  // Monitor bounds in parent-local logical coordinates.
  Rect bounds{.x = -1000000, .y = -1000000, .width = 2000000, .height = 2000000};
  if (monitor != nullptr) {
    bounds = {
        .x = static_cast<std::int32_t>(std::floor(static_cast<float>(monitor->x - parent->rootX) / scale)),
        .y = static_cast<std::int32_t>(std::floor(static_cast<float>(monitor->y - parent->rootY) / scale)),
        .width = static_cast<std::int32_t>(static_cast<float>(monitor->width) / scale),
        .height = static_cast<std::int32_t>(static_cast<float>(monitor->height) / scale),
    };
  }
  auto overflowsX = [&](const Rect& r) { return r.x < bounds.x || r.x + r.width > bounds.x + bounds.width; };
  auto overflowsY = [&](const Rect& r) { return r.y < bounds.y || r.y + r.height > bounds.y + bounds.height; };

  Rect rect = positionFor(m_config, m_config.anchor, m_config.gravity, m_config.offsetX, m_config.offsetY);
  const std::uint32_t adjust = m_config.constraintAdjustment;
  // Flip keeps its result only when it removes the overflow on that axis (xdg_positioner rules).
  if ((adjust & kFlipX) != 0 && overflowsX(rect)) {
    const Rect flipped =
        positionFor(m_config, flipX(m_config.anchor), flipX(m_config.gravity), -m_config.offsetX, m_config.offsetY);
    Rect candidate = rect;
    candidate.x = flipped.x;
    if (!overflowsX(candidate)) {
      rect = candidate;
    }
  }
  if ((adjust & kFlipY) != 0 && overflowsY(rect)) {
    const Rect flipped =
        positionFor(m_config, flipY(m_config.anchor), flipY(m_config.gravity), m_config.offsetX, -m_config.offsetY);
    Rect candidate = rect;
    candidate.y = flipped.y;
    if (!overflowsY(candidate)) {
      rect = candidate;
    }
  }
  if ((adjust & kSlideX) != 0 && overflowsX(rect)) {
    rect.x = std::clamp(rect.x, bounds.x, std::max(bounds.x, bounds.x + bounds.width - rect.width));
  }
  if ((adjust & kSlideY) != 0 && overflowsY(rect)) {
    rect.y = std::clamp(rect.y, bounds.y, std::max(bounds.y, bounds.y + bounds.height - rect.height));
  }

  m_configuredX = rect.x;
  m_configuredY = rect.y;
  kLog.debug(
      "place: anchor rect {}x{}+{}+{} anchor={} gravity={} offset {},{} adjust={} size {}x{} parent root {},{} -> "
      "{},{}",
      m_config.anchorWidth, m_config.anchorHeight, m_config.anchorX, m_config.anchorY, m_config.anchor,
      m_config.gravity, m_config.offsetX, m_config.offsetY, m_config.constraintAdjustment, m_config.width,
      m_config.height, parent->rootX, parent->rootY, rect.x, rect.y
  );
  m_surface.setFixedGeometry(
      parent->rootX + static_cast<std::int32_t>(std::lround(static_cast<float>(rect.x) * scale)),
      parent->rootY + static_cast<std::int32_t>(std::lround(static_cast<float>(rect.y) * scale)),
      static_cast<std::uint32_t>(std::ceil(static_cast<float>(rect.width) * scale)),
      static_cast<std::uint32_t>(std::ceil(static_cast<float>(rect.height) * scale))
  );
  return true;
}

bool X11PopupSurface::resize(std::uint32_t width, std::uint32_t height, bool /*commit*/) {
  m_config.width = std::max(width, 1U);
  m_config.height = std::max(height, 1U);
  return place();
}

bool X11PopupSurface::repositionAnchor(const PopupSurfaceConfig& anchorConfig, bool /*commit*/) {
  m_config.anchorX = anchorConfig.anchorX;
  m_config.anchorY = anchorConfig.anchorY;
  m_config.anchorWidth = std::max(anchorConfig.anchorWidth, 1);
  m_config.anchorHeight = std::max(anchorConfig.anchorHeight, 1);
  m_config.parentWidth = anchorConfig.parentWidth;
  m_config.parentHeight = anchorConfig.parentHeight;
  m_config.anchor = anchorConfig.anchor;
  m_config.gravity = anchorConfig.gravity;
  m_config.constraintAdjustment = anchorConfig.constraintAdjustment;
  m_config.offsetX = anchorConfig.offsetX;
  m_config.offsetY = anchorConfig.offsetY;
  return place();
}

void X11PopupSurface::dismissFromOutside() {
  auto callback = std::move(m_dismissedCallback);
  if (callback) {
    callback(); // usually destroys this popup
  }
}
