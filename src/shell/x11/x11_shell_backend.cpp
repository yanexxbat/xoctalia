#include "shell/x11/x11_shell_backend.h"

#include "shell/lockscreen/foreign_session_lock.h"
#include "shell/x11/x11_session_lock.h"
#include "shell/x11/x11_toplevel_surface.h"

#include "core/deferred_call.h"
#include "core/input/input_events.h"
#include "core/log.h"
#include "shell/wayland/capture_globals.h"
#include "shell/wayland/output_power_globals.h"
#include "shell/wayland/shell_globals.h"
#include "shell/wayland/virtual_keyboard_service.h"
#include "shell/x11/x11_clipboard.h"
#include "shell/x11/x11_idle_notifier.h"
#include "shell/x11/x11_layer_surface.h"
#include "shell/x11/x11_popup_surface.h"
#include "shell/x11/x11_shell_window.h"
#include "shell/x11/x11_toplevels.h"
#include "wayland/output_scale.h"
#include "x11/x11_capture.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <linux/input-event-codes.h>
#include <optional>
#include <utility>

namespace {

  constexpr Logger kLog("x11");

} // namespace

X11ShellBackend::X11ShellBackend(WaylandConnection& wayland) : m_wayland(wayland) {}

X11ShellBackend::~X11ShellBackend() {
  m_toplevels.reset();
  m_clipboard.reset();
  if (m_idleNotifier != nullptr) {
    m_wayland.extension<ShellGlobals>().setForeignIdleNotifier(nullptr);
    m_wayland.extension<ShellGlobals>().setForeignGammaControl(nullptr);
    m_wayland.extension<OutputPowerGlobals>().setForeignSetMode({});
    m_wayland.extension<ScreencopyGlobals>().setForeignCapture({});
    m_wayland.extension<ImageCaptureGlobals>().setForeignToplevelCapture({});
    m_idleNotifier.reset();
  }
  if (m_outsideClickListener != 0) {
    m_x11.removeGlobalButtonListener(m_outsideClickListener);
  }
  if (m_rootStackHook != 0) {
    m_x11.removeEventHook(m_rootStackHook);
  }
  if (m_installed) {
    setForeignLayerSurfaceFactory({});
    setForeignPopupWindowFactory({});
  setForeignToplevelWindowFactory({});
    setForeignSessionLockFactory({});
    m_wayland.setForeignDisplaySource(nullptr);
  }
}

bool X11ShellBackend::connect(std::string& error) {
  if (!m_x11.connect(nullptr, error)) {
    return false;
  }
  m_wayland.setForeignDisplaySource(this);
  setForeignLayerSurfaceFactory([this](LayerSurfaceConfig config) { return createLayerSurface(std::move(config)); });
  setForeignPopupWindowFactory([this] { return createPopupWindow(); });
  setForeignToplevelWindowFactory([this]() -> std::unique_ptr<ToplevelWindow> {
    return std::make_unique<X11ToplevelSurface>(*this);
  });
  setForeignSessionLockFactory([this](ForeignSessionLock::Events events) -> std::unique_ptr<ForeignSessionLock> {
    return std::make_unique<X11SessionLock>(*this, std::move(events));
  });
  m_idleNotifier = std::make_unique<X11IdleNotifier>(m_x11);
  m_wayland.extension<ShellGlobals>().setForeignIdleNotifier(m_idleNotifier.get());
  m_wayland.extension<ShellGlobals>().setForeignGammaControl(this);
  m_wayland.extension<OutputPowerGlobals>().setForeignSetMode([this](bool on) { return m_x11.setDisplayPower(on); });
  m_wayland.extension<ScreencopyGlobals>().setForeignCapture(
      [this](wl_output* output, std::optional<LogicalRect> region, bool cursor, std::string& captureError) {
        return captureOutput(output, region, cursor, captureError);
      }
  );
  m_installed = true;
  {
    // SubstructureNotify on the root, for restackShellWindows(); X11Connection selects the other two.
    const std::uint32_t rootMask =
        XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(m_x11.xcb(), m_x11.root(), XCB_CW_EVENT_MASK, &rootMask);
    m_rootStackHook =
        m_x11.addEventHook([this](const xcb_generic_event_t* event) { return onRootSubstructureEvent(event); });
  }
  m_x11.setKeyboardStateCallback([this](bool layoutChanged, bool modifiersChanged) {
    if (modifiersChanged) {
      m_wayland.dispatchForeignKeyboardModifiers(m_x11.keyModifiers());
    }
    if (layoutChanged) {
      m_wayland.dispatchForeignKeyboardLayoutChange();
      if (m_layoutChangeListener) {
        m_layoutChangeListener();
      }
    }
  });
  m_x11.setMonitorsChangedCallback([this] {
    publishOutputs();
    for (X11ShellWindow* surface : std::vector<X11ShellWindow*>(m_surfaces)) {
      surface->x11Surface().syncMonitor();
    }
  });
  m_x11.setReservationsChangedCallback([this] {
    for (X11ShellWindow* surface : std::vector<X11ShellWindow*>(m_surfaces)) {
      surface->x11Surface().syncMonitor(); // re-places exclusive-zone-0 surfaces around the docks
    }
  });
  publishOutputs();
  return true;
}

wl_output* X11ShellBackend::outputFor(std::uint32_t monitorId) {
  auto& identity = m_outputIdentities[monitorId];
  if (identity == nullptr) {
    identity = std::make_unique<OutputIdentity>(OutputIdentity{.monitorId = monitorId});
  }
  return reinterpret_cast<wl_output*>(identity.get());
}

std::optional<std::uint32_t> X11ShellBackend::monitorFor(wl_output* output) const {
  for (const auto& [monitorId, identity] : m_outputIdentities) {
    if (reinterpret_cast<wl_output*>(identity.get()) == output) {
      return monitorId;
    }
  }
  return std::nullopt;
}

void X11ShellBackend::publishOutputs() {
  const float scale = m_x11.uiScale() > 0.0F ? m_x11.uiScale() : 1.0F;
  std::vector<WaylandOutput> outputs;
  outputs.reserve(m_x11.monitors().size());
  for (const X11Monitor& monitor : m_x11.monitors()) {
    WaylandOutput out;
    out.name = monitor.id;
    out.interfaceName = "x11-randr-monitor";
    out.connectorName = monitor.name;
    out.description =
        std::format("{} ({}x{} at {:.0f} Hz, X11)", monitor.name, monitor.width, monitor.height, monitor.refreshHz);
    out.version = 4;
    out.output = outputFor(monitor.id);
    out.scale = std::max(1, static_cast<std::int32_t>(std::lround(scale)));
    out.width = static_cast<std::int32_t>(monitor.width);
    out.height = static_cast<std::int32_t>(monitor.height);
    out.logicalWidth = static_cast<std::int32_t>(std::lround(static_cast<float>(monitor.width) / scale));
    out.logicalHeight = static_cast<std::int32_t>(std::lround(static_cast<float>(monitor.height) / scale));
    out.logicalX = static_cast<std::int32_t>(std::lround(static_cast<float>(monitor.x) / scale));
    out.logicalY = static_cast<std::int32_t>(std::lround(static_cast<float>(monitor.y) / scale));
    out.done = true;
    out.configuredScaleNumerator =
        static_cast<std::int32_t>(std::lround(scale * static_cast<float>(wayland::kScaleNumeratorBase)));
    outputs.push_back(std::move(out));
  }
  // Primary monitor first: shell code that falls back to "the first output" then picks it.
  std::ranges::stable_sort(outputs, [this](const WaylandOutput& a, const WaylandOutput& b) {
    const X11Monitor* primary = m_x11.primaryMonitor();
    const bool aPrimary = primary != nullptr && a.name == primary->id;
    const bool bPrimary = primary != nullptr && b.name == primary->id;
    return aPrimary && !bPrimary;
  });
  m_wayland.setForeignOutputs(std::move(outputs));
}

std::unique_ptr<ShellLayerSurface> X11ShellBackend::createLayerSurface(LayerSurfaceConfig config) {
  return std::make_unique<X11LayerSurface>(*this, std::move(config));
}

std::uint32_t X11ShellBackend::gammaSize(wl_output* output) {
  const std::optional<std::uint32_t> monitor = monitorFor(output);
  return monitor.has_value() ? m_x11.monitorGammaSize(*monitor) : 0;
}

bool X11ShellBackend::setGamma(wl_output* output, const std::vector<std::uint16_t>& planarRamp) {
  const std::optional<std::uint32_t> monitor = monitorFor(output);
  return monitor.has_value() && m_x11.setMonitorGamma(*monitor, planarRamp);
}

void X11ShellBackend::restoreGamma(wl_output* output) {
  if (const std::optional<std::uint32_t> monitor = monitorFor(output); monitor.has_value()) {
    m_x11.restoreMonitorGamma(*monitor);
  }
}

void X11ShellBackend::attachVirtualKeyboard(VirtualKeyboardService& service) {
  service.setForeignSender([this](VirtualPasteShortcut shortcut) {
    switch (shortcut) {
    case VirtualPasteShortcut::CtrlV:
      return m_x11.sendKeyChord({KEY_LEFTCTRL, KEY_V});
    case VirtualPasteShortcut::CtrlShiftV:
      return m_x11.sendKeyChord({KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_V});
    case VirtualPasteShortcut::ShiftInsert:
      return m_x11.sendKeyChord({KEY_LEFTSHIFT, KEY_INSERT});
    }
    return false;
  });
}

void X11ShellBackend::attachClipboard(ClipboardService& service) {
  if (m_clipboard == nullptr) {
    m_clipboard = std::make_unique<X11Clipboard>(m_x11);
  }
  if (!m_clipboard->attach(service)) {
    kLog.warn("clipboard service could not bind to the X11 selection");
  }
}

void X11ShellBackend::setIdleInhibited(bool inhibited) {
  if (m_idleNotifier != nullptr) {
    m_idleNotifier->setInhibited(inhibited);
  }
}

void X11ShellBackend::attachToplevels(WaylandToplevels& model) {
  m_toplevels = std::make_unique<X11Toplevels>(*this, model);
  model.setHandlesAreCaptureIdentities(true);
  m_wayland.extension<ImageCaptureGlobals>().setForeignToplevelCapture(
      [this](ext_foreign_toplevel_handle_v1* handle, std::string& error) { return captureToplevel(handle, error); }
  );
}

std::optional<ScreencopyImage> X11ShellBackend::captureToplevel(ext_foreign_toplevel_handle_v1* handle, std::string& error) {
  const xcb_window_t window = m_toplevels != nullptr
      ? m_toplevels->windowFor(reinterpret_cast<zwlr_foreign_toplevel_handle_v1*>(handle))
      : static_cast<xcb_window_t>(XCB_WINDOW_NONE);
  if (window == XCB_WINDOW_NONE) {
    error = "unknown window";
    return std::nullopt;
  }
  std::optional<X11CaptureImage> captured = captureWindowContents(m_x11, window, error);
  if (!captured.has_value()) {
    return std::nullopt;
  }
  ScreencopyImage image;
  image.width = captured->width;
  image.height = captured->height;
  image.rgba = std::move(captured->rgba);
  return image;
}

std::unique_ptr<PopupWindow> X11ShellBackend::createPopupWindow() { return std::make_unique<X11PopupSurface>(*this); }

X11LayerSurface* X11ShellBackend::layerSurfaceFor(zwlr_layer_surface_v1* identity) const {
  for (X11ShellWindow* window : m_surfaces) {
    if (auto* layer = dynamic_cast<X11LayerSurface*>(window); layer != nullptr && layer->layerSurface() == identity) {
      return layer;
    }
  }
  return nullptr;
}

X11ToplevelSurface* X11ShellBackend::toplevelFor(xdg_surface* identity) const {
  for (X11ShellWindow* window : m_surfaces) {
    if (auto* toplevel = dynamic_cast<X11ToplevelSurface*>(window); toplevel != nullptr && toplevel->xdgSurface() == identity) {
      return toplevel;
    }
  }
  return nullptr;
}

X11PopupSurface* X11ShellBackend::popupFor(xdg_surface* identity) const {
  for (X11ShellWindow* window : m_surfaces) {
    if (auto* popup = dynamic_cast<X11PopupSurface*>(window); popup != nullptr && popup->xdgSurface() == identity) {
      return popup;
    }
  }
  return nullptr;
}

X11LayerSurface* X11ShellBackend::backgroundSurfaceFor(std::uint32_t monitorId) const {
  X11LayerSurface* found = nullptr;
  for (X11ShellWindow* window : m_surfaces) {
    auto* layer = dynamic_cast<X11LayerSurface*>(window);
    if (layer != nullptr
        && layer->layer() == LayerShellLayer::Background
        && layer->x11Surface().window() != XCB_WINDOW_NONE
        && layer->x11Surface().monitorId() == monitorId) {
      found = layer;
    }
  }
  return found;
}

void X11ShellBackend::registerSurface(X11ShellWindow& surface) {
  m_surfaces.push_back(&surface);
  refreshOutsideClickWatch();
}

void X11ShellBackend::refreshOutsideClickWatch() {
  const bool wanted =
      std::ranges::any_of(m_surfaces, [](X11ShellWindow* surface) { return surface->watchesOutsideClicks(); });
  if (wanted && m_outsideClickListener == 0 && m_x11.globalButtonEventsAvailable()) {
    m_outsideClickListener =
        m_x11.addGlobalButtonListener([this](std::int32_t x, std::int32_t y) { onOutsideClick(x, y); });
  } else if (!wanted && m_outsideClickListener != 0) {
    m_x11.removeGlobalButtonListener(m_outsideClickListener);
    m_outsideClickListener = 0;
  }
}

void X11ShellBackend::onOutsideClick(std::int32_t x, std::int32_t y) {
  auto contains = [x, y](X11ShellWindow* window) {
    const X11Surface& surface = window->x11Surface();
    return surface.mapped() && surface.containsRootPoint(x, y);
  };
  // Grabbing popups close on any press outside every popup (the xdg_popup grab), topmost first. Dismissal usually
  // destroys the popup, so walk a copy and skip windows that are gone.
  const bool onPopup = std::ranges::any_of(m_surfaces, [&](X11ShellWindow* window) {
    return dynamic_cast<X11PopupSurface*>(window) != nullptr && contains(window);
  });
  if (!onPopup) {
    const std::vector<X11ShellWindow*> snapshot = m_surfaces;
    for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
      if (std::ranges::contains(m_surfaces, *it) && (*it)->isGrabbingPopup()) {
        (*it)->dismissFromOutside();
      }
    }
  }
  // Panels close on a press outside every shell window. Desktop-role surfaces (wallpaper, desktop widgets) sit
  // below everything, like the area a Wayland click shield covers, so a click there counts as outside.
  const bool onShellWindow = std::ranges::any_of(m_surfaces, [&](X11ShellWindow* window) {
    return window->x11Surface().config().role != X11SurfaceRole::Desktop && contains(window);
  });
  if (!onShellWindow && m_outsideClickCallback) {
    m_outsideClickCallback();
  }
}

void X11ShellBackend::unregisterSurface(X11ShellWindow& surface) {
  const bool hadGrab = surface.isGrabbingPopup();
  std::erase(m_surfaces, &surface);
  refreshOutsideClickWatch();
  if (hadGrab) {
    // The popup's keyboard grab was this client's only grab; give it back to the topmost Exclusive surface.
    restoreKeyboardGrab();
  }
  wl_surface* identity = surface.wlSurface();
  m_wayland.unregisterSurface(identity);
  if (m_pointerSurface == identity) {
    m_pointerSurface = nullptr;
  }
  if (m_keyboardSurface == identity) {
    m_keyboardSurface = nullptr;
  }
}

void X11ShellBackend::restoreKeyboardGrab() {
  for (auto it = m_surfaces.rbegin(); it != m_surfaces.rend(); ++it) {
    if ((*it)->x11Surface().config().keyboard == X11Keyboard::Exclusive && (*it)->x11Surface().mapped()) {
      (*it)->x11Surface().reacquireKeyboardGrab();
      break;
    }
  }
}

std::optional<ScreencopyImage> X11ShellBackend::captureOutput(
    wl_output* output, std::optional<LogicalRect> region, bool cursor, std::string& error
) {
  const std::optional<std::uint32_t> monitorId = monitorFor(output);
  const X11Monitor* monitor = monitorId.has_value() ? m_x11.findMonitor(*monitorId) : nullptr;
  if (monitor == nullptr) {
    error = "unknown output";
    return std::nullopt;
  }
  int x = monitor->x;
  int y = monitor->y;
  int width = static_cast<int>(monitor->width);
  int height = static_cast<int>(monitor->height);
  if (region.has_value() && region->width > 0 && region->height > 0) {
    // Logical -> pixels with the single X11 UI scale, clipped to the monitor.
    const float scale = m_x11.uiScale() > 0.0F ? m_x11.uiScale() : 1.0F;
    const int rx = static_cast<int>(std::lround(static_cast<float>(region->x) * scale));
    const int ry = static_cast<int>(std::lround(static_cast<float>(region->y) * scale));
    const int rw = static_cast<int>(std::lround(static_cast<float>(region->width) * scale));
    const int rh = static_cast<int>(std::lround(static_cast<float>(region->height) * scale));
    const int x0 = std::clamp(rx, 0, width);
    const int y0 = std::clamp(ry, 0, height);
    const int x1 = std::clamp(rx + rw, 0, width);
    const int y1 = std::clamp(ry + rh, 0, height);
    x += x0;
    y += y0;
    width = x1 - x0;
    height = y1 - y0;
  }
  std::optional<X11CaptureImage> captured = captureScreenRect(m_x11, x, y, width, height, cursor, error);
  if (!captured.has_value()) {
    return std::nullopt;
  }
  ScreencopyImage image;
  image.width = captured->width;
  image.height = captured->height;
  image.rgba = std::move(captured->rgba);
  return image;
}

bool X11ShellBackend::onRootSubstructureEvent(const xcb_generic_event_t* event) {
  const std::uint8_t type = event->response_type & 0x7F;
  switch (type) {
  case XCB_MAP_NOTIFY:
  case XCB_CONFIGURE_NOTIFY:
  case XCB_UNMAP_NOTIFY:
  case XCB_DESTROY_NOTIFY:
  case XCB_CREATE_NOTIFY:
  case XCB_REPARENT_NOTIFY:
  case XCB_GRAVITY_NOTIFY:
  case XCB_CIRCULATE_NOTIFY:
    break;
  default:
    return false;
  }
  // All of these carry (event or parent, window) at the same offsets.
  const auto* notify = reinterpret_cast<const xcb_map_notify_event_t*>(event);
  if (notify->event != m_x11.root() || notify->window == m_x11.root()) {
    return false; // StructureNotify on a window itself: normal dispatch
  }
  if (type == XCB_MAP_NOTIFY || type == XCB_CONFIGURE_NOTIFY || type == XCB_CIRCULATE_NOTIFY) {
    const bool ours = std::ranges::any_of(m_surfaces, [notify](X11ShellWindow* window) {
      return window->x11Surface().window() == notify->window;
    });
    if (!ours) {
      queueRestack();
    }
  }
  return true; // selected only for this; the same events reach our own windows through StructureNotify
}

void X11ShellBackend::queueRestack() {
  if (m_restackQueued) {
    return;
  }
  m_restackQueued = true;
  DeferredCall::callLater([this, alive = std::weak_ptr<int>(m_alive)] {
    if (alive.expired()) {
      return;
    }
    m_restackQueued = false;
    restackShellWindows();
  });
}

void X11ShellBackend::restackShellWindows() {
  xcb_connection_t* conn = m_x11.xcb();
  if (conn == nullptr) {
    return;
  }
  const std::uint32_t above = XCB_STACK_MODE_ABOVE;
  bool any = false;
  auto raise = [&](X11ShellWindow* window) {
    const X11Surface& surface = window->x11Surface();
    if (surface.window() != XCB_WINDOW_NONE && surface.mapped()) {
      xcb_configure_window(conn, surface.window(), XCB_CONFIG_WINDOW_STACK_MODE, &above);
      any = true;
    }
  };
  for (X11ShellWindow* window : m_surfaces) { // creation order: popups after their parents
    const X11SurfaceRole role = window->x11Surface().config().role;
    if (!window->isLockSurface() && (role == X11SurfaceRole::Overlay || role == X11SurfaceRole::Popup)) {
      raise(window);
    }
  }
  for (X11ShellWindow* window : m_surfaces) {
    if (window->isLockSurface()) {
      raise(window);
    }
  }
  if (any) {
    m_x11.flush();
  }
}

std::vector<X11LayerSurface*> X11ShellBackend::lockSurfaces() const {
  std::vector<X11LayerSurface*> result;
  for (X11ShellWindow* window : m_surfaces) {
    if (window->isLockSurface()) {
      if (auto* layer = dynamic_cast<X11LayerSurface*>(window); layer != nullptr) {
        result.push_back(layer);
      }
    }
  }
  return result;
}

void X11ShellBackend::attachSurfaceToOutput(X11ShellWindow& surface, wl_output* output) {
  m_wayland.registerSurfaceOutput(surface.wlSurface(), output);
}

X11ShellWindow* X11ShellBackend::surfaceFor(wl_surface* identity) const {
  for (X11ShellWindow* surface : m_surfaces) {
    if (surface->wlSurface() == identity) {
      return surface;
    }
  }
  return nullptr;
}

void X11ShellBackend::onSurfacePointer(X11ShellWindow& surface, const PointerEvent& event) {
  PointerEvent routed = event;
  routed.surface = surface.wlSurface();
  routed.serial = ++m_serial;
  switch (event.type) {
  case PointerEvent::Type::Enter:
    m_pointerSurface = routed.surface;
    break;
  case PointerEvent::Type::Leave:
    if (m_pointerSurface == routed.surface) {
      m_pointerSurface = nullptr;
    }
    break;
  default:
    break;
  }
  if (event.type != PointerEvent::Type::Leave) {
    m_pointerX = routed.sx;
    m_pointerY = routed.sy;
  }
  m_wayland.dispatchForeignPointerEvent(routed);
}

void X11ShellBackend::onSurfaceKey(X11ShellWindow& surface, const KeyboardEvent& event) {
  ++m_serial;
  if (m_keyboardSurface == nullptr) {
    // Exclusive surfaces receive keys through a grab, which has no FocusIn.
    m_keyboardSurface = surface.wlSurface();
  }
  m_wayland.dispatchForeignKeyboardEvent(event);
}

void X11ShellBackend::onSurfaceFocus(X11ShellWindow& surface, bool focused) {
  wl_surface* identity = surface.wlSurface();
  if (focused) {
    if (m_keyboardSurface != nullptr && m_keyboardSurface != identity) {
      m_wayland.dispatchForeignKeyboardFocus(m_keyboardSurface, false);
    }
    m_keyboardSurface = identity;
  } else if (m_keyboardSurface == identity) {
    m_keyboardSurface = nullptr;
  } else {
    return;
  }
  m_wayland.dispatchForeignKeyboardFocus(identity, focused);
}

WaylandSeat::LockKeysState X11ShellBackend::lockKeysState() const {
  const X11Connection::LockKeys keys = m_x11.lockKeys();
  return {.capsLock = keys.capsLock, .numLock = keys.numLock, .scrollLock = keys.scrollLock};
}

std::vector<std::string> X11ShellBackend::keyboardLayoutNames() const { return m_x11.keyboardLayoutNames(); }

void X11ShellBackend::setCursorShape(std::uint32_t /*serial*/, std::uint32_t shape) {
  if (X11ShellWindow* surface = surfaceFor(m_pointerSurface); surface != nullptr) {
    surface->x11Surface().setCursorShape(shape);
  }
}

void X11ShellBackend::hideCursor(std::uint32_t /*serial*/) {
  if (X11ShellWindow* surface = surfaceFor(m_pointerSurface); surface != nullptr) {
    m_x11.hideCursor(surface->x11Surface().window());
  }
}
