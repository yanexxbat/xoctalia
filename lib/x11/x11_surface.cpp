#include "x11/x11_surface.h"

#include "core/deferred_call.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "render/animation/animation_manager.h"
#include "render/render_context.h"
#include "render/scene/node.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ranges>
#include <unistd.h>
#include <xcb/shape.h>
#include <xcb/xcb_icccm.h>

namespace {

  constexpr Logger kLog("x11-surface");

  constexpr auto kPendingContentHold = std::chrono::milliseconds(50);
  constexpr auto kPendingContentPoll = std::chrono::milliseconds(4);
  constexpr int kMaxGrabAttempts = 20;
  constexpr auto kGrabRetryDelay = std::chrono::milliseconds(25);

  bool subtreeHasPendingContent(const Node* node) {
    if (node == nullptr || !node->visible()) {
      return false;
    }
    if (node->hasPendingContent()) {
      return true;
    }
    return std::ranges::any_of(node->children(), [](const auto& child) {
      return subtreeHasPendingContent(child.get());
    });
  }

  float elapsedMs(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - since).count();
  }

} // namespace

X11Surface::X11Surface(X11Connection& connection, X11SurfaceConfig config)
    : m_connection(connection), m_config(std::move(config)) {}

X11Surface::~X11Surface() { destroyWindow(); }

bool X11Surface::overrideRedirect() const noexcept {
  switch (m_config.role) {
  case X11SurfaceRole::Dock:
    // A dock without a strut would be tiled by dwm-style window managers.
    return m_config.exclusiveZone <= 0;
  case X11SurfaceRole::Desktop:
  case X11SurfaceRole::Overlay:
  case X11SurfaceRole::Popup:
    return true;
  case X11SurfaceRole::Normal:
    return false;
  }
  return true;
}

std::uint32_t X11Surface::toPixels(std::int32_t logical) const noexcept {
  if (logical <= 0) {
    return 0;
  }
  return static_cast<std::uint32_t>(std::ceil(static_cast<float>(logical) * m_scale));
}

X11Surface::PixelGeometry X11Surface::computeGeometry(const X11Monitor& monitor) const {
  if (m_fixedGeometry.has_value()) {
    return *m_fixedGeometry;
  }
  // Layer-shell rule: exclusive zone 0 keeps out of the edges our docks reserve, -1 ignores them.
  std::array<std::int32_t, 4> reserved{};
  if (m_config.exclusiveZone == 0) {
    reserved = m_connection.reservedEdges(m_monitorId);
  }
  const std::uint32_t anchor = m_config.anchor;
  const bool left = (anchor & X11Anchor::Left) != 0;
  const bool right = (anchor & X11Anchor::Right) != 0;
  const bool top = (anchor & X11Anchor::Top) != 0;
  const bool bottom = (anchor & X11Anchor::Bottom) != 0;

  const auto mt = static_cast<std::int32_t>(toPixels(m_config.marginTop));
  const auto mr = static_cast<std::int32_t>(toPixels(m_config.marginRight));
  const auto mb = static_cast<std::int32_t>(toPixels(m_config.marginBottom));
  const auto ml = static_cast<std::int32_t>(toPixels(m_config.marginLeft));
  const auto monW = std::max(1, static_cast<std::int32_t>(monitor.width) - reserved[1] - reserved[3]);
  const auto monH = std::max(1, static_cast<std::int32_t>(monitor.height) - reserved[0] - reserved[2]);

  std::int32_t w = static_cast<std::int32_t>(toPixels(static_cast<std::int32_t>(m_config.width)));
  std::int32_t h = static_cast<std::int32_t>(toPixels(static_cast<std::int32_t>(m_config.height)));
  if (w <= 0) {
    w = (left && right) ? monW - ml - mr : monW;
  }
  if (h <= 0) {
    h = (top && bottom) ? monH - mt - mb : monH;
  }
  w = std::max(1, w);
  h = std::max(1, h);

  std::int32_t x = 0;
  if (left && !right) {
    x = ml;
  } else if (right && !left) {
    x = monW - w - mr;
  } else {
    // Both or neither: centered in the space between the margins (layer-shell behaviour).
    x = ml + (monW - ml - mr - w) / 2;
  }
  std::int32_t y = 0;
  if (top && !bottom) {
    y = mt;
  } else if (bottom && !top) {
    y = monH - h - mb;
  } else {
    y = mt + (monH - mt - mb - h) / 2;
  }

  return {
      .x = monitor.x + reserved[3] + x,
      .y = monitor.y + reserved[0] + y,
      .width = static_cast<std::uint32_t>(w),
      .height = static_cast<std::uint32_t>(h),
  };
}

bool X11Surface::initialize(std::uint32_t monitorId) {
  if (m_window != XCB_WINDOW_NONE) {
    return true;
  }
  const X11Monitor* monitor = m_connection.findMonitor(monitorId);
  if (monitor == nullptr || m_connection.xcb() == nullptr) {
    kLog.warn("{}: monitor {} not found", m_config.name, monitorId);
    return false;
  }
  m_monitorId = monitorId;
  m_scale = m_connection.uiScale();
  m_geometry = computeGeometry(*monitor);

  xcb_connection_t* conn = m_connection.xcb();
  const std::uint32_t visual = m_connection.renderVisual();
  const std::uint8_t depth = m_connection.visualDepth(visual);
  m_window = xcb_generate_id(conn);

  std::uint32_t eventMask = XCB_EVENT_MASK_EXPOSURE
      | XCB_EVENT_MASK_STRUCTURE_NOTIFY
      | XCB_EVENT_MASK_KEY_PRESS
      | XCB_EVENT_MASK_KEY_RELEASE
      | XCB_EVENT_MASK_FOCUS_CHANGE;
  if (!m_connection.extensions().xinput2) {
    eventMask |= XCB_EVENT_MASK_BUTTON_PRESS
        | XCB_EVENT_MASK_BUTTON_RELEASE
        | XCB_EVENT_MASK_POINTER_MOTION
        | XCB_EVENT_MASK_ENTER_WINDOW
        | XCB_EVENT_MASK_LEAVE_WINDOW;
  }
  // Values in XCB_CW_* bit order.
  const std::array<std::uint32_t, 5> values = {
      0, // back pixel: transparent until the first frame
      0, // border pixel (required with a non-default visual)
      overrideRedirect() ? 1U : 0U,
      eventMask,
      m_connection.colormapFor(visual),
  };
  const xcb_void_cookie_t cookie = xcb_create_window_checked(
      conn, depth, m_window, m_connection.root(), static_cast<std::int16_t>(m_geometry.x),
      static_cast<std::int16_t>(m_geometry.y), static_cast<std::uint16_t>(m_geometry.width),
      static_cast<std::uint16_t>(m_geometry.height), 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, visual,
      XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP,
      values.data()
  );
  if (xcb_generic_error_t* error = xcb_request_check(conn, cookie); error != nullptr) {
    kLog.warn("{}: xcb_create_window failed (error {})", m_config.name, static_cast<int>(error->error_code));
    std::free(error);
    m_window = XCB_WINDOW_NONE;
    return false;
  }

  m_connection.registerWindow(m_window, this);
  m_connection.selectPointerInput(m_window);
  setWindowProperties();
  applyStrut();
  applyInputShape();

  m_running = true;
  updateLogicalSize(m_geometry.width, m_geometry.height);
  // Like the Wayland Surface: the render target exists before the first configure, so layout code run from the
  // configure callback can measure text with the target's renderer. EGL talks to the server on its own connection.
  m_connection.sync();
  (void)ensureRenderTarget();
  if (m_configureCallback) {
    m_configureCallback(m_width, m_height);
  }
  m_updateRequested = true;
  m_layoutRequested = true;

  if (m_visible) {
    xcb_map_window(conn, m_window);
    restack();
  }
  m_connection.flush();
  kLog.debug(
      "{}: window 0x{:x} {}x{}+{}+{} on {} (scale {:.2F}, {})", m_config.name, m_window, m_geometry.width,
      m_geometry.height, m_geometry.x, m_geometry.y, monitor->name, m_scale,
      overrideRedirect() ? "override-redirect" : "managed"
  );
  kick();
  return true;
}

void X11Surface::setWindowProperties() {
  xcb_connection_t* conn = m_connection.xcb();
  const xcb_atom_t utf8 = m_connection.atom("UTF8_STRING");

  const std::string& title = m_config.title.empty() ? m_config.name : m_config.title;
  xcb_change_property(
      conn, XCB_PROP_MODE_REPLACE, m_window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
      static_cast<std::uint32_t>(title.size()), title.data()
  );
  xcb_change_property(
      conn, XCB_PROP_MODE_REPLACE, m_window, m_connection.atom("_NET_WM_NAME"), utf8, 8,
      static_cast<std::uint32_t>(title.size()), title.data()
  );
  std::string wmClass = m_config.name;
  wmClass.push_back('\0');
  wmClass += m_config.wmClass;
  wmClass.push_back('\0');
  xcb_change_property(
      conn, XCB_PROP_MODE_REPLACE, m_window, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
      static_cast<std::uint32_t>(wmClass.size()), wmClass.data()
  );
  const auto pid = static_cast<std::uint32_t>(::getpid());
  xcb_change_property(
      conn, XCB_PROP_MODE_REPLACE, m_window, m_connection.atom("_NET_WM_PID"), XCB_ATOM_CARDINAL, 32, 1, &pid
  );

  const char* typeName = "_NET_WM_WINDOW_TYPE_NORMAL";
  std::vector<xcb_atom_t> states;
  switch (m_config.role) {
  case X11SurfaceRole::Dock:
    typeName = "_NET_WM_WINDOW_TYPE_DOCK";
    states = {m_connection.atom("_NET_WM_STATE_ABOVE"), m_connection.atom("_NET_WM_STATE_STICKY")};
    break;
  case X11SurfaceRole::Desktop:
    typeName = "_NET_WM_WINDOW_TYPE_DESKTOP";
    states = {m_connection.atom("_NET_WM_STATE_BELOW"), m_connection.atom("_NET_WM_STATE_STICKY")};
    break;
  case X11SurfaceRole::Overlay:
    typeName = "_NET_WM_WINDOW_TYPE_NOTIFICATION";
    states = {m_connection.atom("_NET_WM_STATE_ABOVE"), m_connection.atom("_NET_WM_STATE_STICKY")};
    break;
  case X11SurfaceRole::Popup:
    typeName = "_NET_WM_WINDOW_TYPE_POPUP_MENU";
    states = {m_connection.atom("_NET_WM_STATE_ABOVE")};
    break;
  case X11SurfaceRole::Normal:
    break;
  }
  if (m_config.role != X11SurfaceRole::Normal) {
    states.push_back(m_connection.atom("_NET_WM_STATE_SKIP_TASKBAR"));
    states.push_back(m_connection.atom("_NET_WM_STATE_SKIP_PAGER"));
    const std::uint32_t allDesktops = 0xFFFFFFFFU;
    xcb_change_property(
        conn, XCB_PROP_MODE_REPLACE, m_window, m_connection.atom("_NET_WM_DESKTOP"), XCB_ATOM_CARDINAL, 32, 1,
        &allDesktops
    );
    // No decorations (Motif hints: flags = decorations, decorations = 0).
    const std::array<std::uint32_t, 5> motif = {2, 0, 0, 0, 0};
    const xcb_atom_t motifAtom = m_connection.atom("_MOTIF_WM_HINTS");
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, m_window, motifAtom, motifAtom, 32, 5, motif.data());
  }
  const xcb_atom_t type = m_connection.atom(typeName);
  xcb_change_property(
      conn, XCB_PROP_MODE_REPLACE, m_window, m_connection.atom("_NET_WM_WINDOW_TYPE"), XCB_ATOM_ATOM, 32, 1, &type
  );
  if (!states.empty()) {
    xcb_change_property(
        conn, XCB_PROP_MODE_REPLACE, m_window, m_connection.atom("_NET_WM_STATE"), XCB_ATOM_ATOM, 32,
        static_cast<std::uint32_t>(states.size()), states.data()
    );
  }

  xcb_icccm_wm_hints_t hints{};
  xcb_icccm_wm_hints_set_input(
      &hints, m_config.keyboard != X11Keyboard::None || m_config.role == X11SurfaceRole::Normal ? 1 : 0
  );
  xcb_icccm_wm_hints_set_normal(&hints);
  xcb_icccm_set_wm_hints(conn, m_window, &hints);

  xcb_size_hints_t sizeHints{};
  xcb_icccm_size_hints_set_position(&sizeHints, 1, m_geometry.x, m_geometry.y);
  xcb_icccm_size_hints_set_size(
      &sizeHints, 1, static_cast<std::int32_t>(m_geometry.width), static_cast<std::int32_t>(m_geometry.height)
  );
  if (m_config.role == X11SurfaceRole::Normal && (m_minWidth > 0 || m_minHeight > 0)) {
    xcb_icccm_size_hints_set_min_size(
        &sizeHints, static_cast<std::int32_t>(toPixels(static_cast<std::int32_t>(m_minWidth))),
        static_cast<std::int32_t>(toPixels(static_cast<std::int32_t>(m_minHeight)))
    );
  }
  if (m_config.role != X11SurfaceRole::Normal) {
    // Shell windows have the size the shell gives them.
    xcb_icccm_size_hints_set_min_size(
        &sizeHints, static_cast<std::int32_t>(m_geometry.width), static_cast<std::int32_t>(m_geometry.height)
    );
    xcb_icccm_size_hints_set_max_size(
        &sizeHints, static_cast<std::int32_t>(m_geometry.width), static_cast<std::int32_t>(m_geometry.height)
    );
  }
  xcb_icccm_set_wm_normal_hints(conn, m_window, &sizeHints);

  if (m_config.role == X11SurfaceRole::Normal) {
    xcb_atom_t deleteWindow = m_connection.atom("WM_DELETE_WINDOW");
    xcb_icccm_set_wm_protocols(conn, m_window, m_connection.atom("WM_PROTOCOLS"), 1, &deleteWindow);
  }
}

void X11Surface::applyStrut() {
  if (m_window == XCB_WINDOW_NONE) {
    return;
  }
  if (m_config.role != X11SurfaceRole::Dock) {
    m_connection.setReservation(m_window, m_monitorId, {});
    return;
  }
  xcb_connection_t* conn = m_connection.xcb();
  const xcb_atom_t partial = m_connection.atom("_NET_WM_STRUT_PARTIAL");
  const xcb_atom_t plain = m_connection.atom("_NET_WM_STRUT");
  const X11Monitor* monitor = m_connection.findMonitor(m_monitorId);
  if (monitor == nullptr || m_config.exclusiveZone <= 0) {
    m_connection.setReservation(m_window, m_monitorId, {});
    xcb_delete_property(conn, m_window, partial);
    xcb_delete_property(conn, m_window, plain);
    return;
  }

  // Struts are measured from the edges of the root window; VXWM's externalbars applies them per monitor using the
  // start/end ranges.
  const auto screenW = static_cast<std::int64_t>(m_connection.screenWidth());
  const auto screenH = static_cast<std::int64_t>(m_connection.screenHeight());
  const std::int64_t monX = monitor->x;
  const std::int64_t monY = monitor->y;
  const std::int64_t monR = monX + monitor->width;
  const std::int64_t monB = monY + monitor->height;
  std::array<std::int64_t, 12> s{};
  std::array<std::int32_t, 4> edges{}; // top, right, bottom, left on this monitor
  const std::uint32_t anchor = m_config.anchor;
  const bool left = (anchor & X11Anchor::Left) != 0;
  const bool right = (anchor & X11Anchor::Right) != 0;
  const bool top = (anchor & X11Anchor::Top) != 0;
  const bool bottom = (anchor & X11Anchor::Bottom) != 0;
  const auto zone = [this](std::int32_t margin) {
    return static_cast<std::int64_t>(toPixels(m_config.exclusiveZone)) + toPixels(margin);
  };
  // The exclusive edge is the single anchored edge that is not part of a stretched axis (layer-shell rule).
  if (top && !bottom) {
    edges[0] = static_cast<std::int32_t>(zone(m_config.marginTop));
    s[2] = monY + edges[0];
    s[8] = monX;
    s[9] = monR - 1;
  } else if (bottom && !top) {
    edges[2] = static_cast<std::int32_t>(zone(m_config.marginBottom));
    s[3] = (screenH - monB) + edges[2];
    s[10] = monX;
    s[11] = monR - 1;
  } else if (left && !right) {
    edges[3] = static_cast<std::int32_t>(zone(m_config.marginLeft));
    s[0] = monX + edges[3];
    s[4] = monY;
    s[5] = monB - 1;
  } else if (right && !left) {
    edges[1] = static_cast<std::int32_t>(zone(m_config.marginRight));
    s[1] = (screenW - monR) + edges[1];
    s[6] = monY;
    s[7] = monB - 1;
  } else {
    m_connection.setReservation(m_window, m_monitorId, {});
    xcb_delete_property(conn, m_window, partial);
    xcb_delete_property(conn, m_window, plain);
    return;
  }
  m_connection.setReservation(m_window, m_monitorId, edges);
  std::array<std::uint32_t, 12> values{};
  for (std::size_t i = 0; i < values.size(); ++i) {
    values[i] = static_cast<std::uint32_t>(std::max<std::int64_t>(0, s[i]));
  }
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, m_window, partial, XCB_ATOM_CARDINAL, 32, 12, values.data());
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, m_window, plain, XCB_ATOM_CARDINAL, 32, 4, values.data());
}

void X11Surface::applyInputShape() {
  if (m_window == XCB_WINDOW_NONE || !m_connection.extensions().shape) {
    return;
  }
  xcb_connection_t* conn = m_connection.xcb();
  if (m_clickThrough) {
    xcb_shape_rectangles(
        conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED, m_window, 0, 0, 0, nullptr
    );
    return;
  }
  if (m_inputRegion.empty()) {
    // Reset to the default (whole window).
    xcb_shape_mask(conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, m_window, 0, 0, XCB_PIXMAP_NONE);
    return;
  }
  std::vector<xcb_rectangle_t> rects;
  rects.reserve(m_inputRegion.size());
  for (const auto& r : m_inputRegion) {
    const auto x = static_cast<std::int32_t>(std::floor(static_cast<float>(r.x) * m_scale));
    const auto y = static_cast<std::int32_t>(std::floor(static_cast<float>(r.y) * m_scale));
    const auto w = static_cast<std::int32_t>(std::ceil(static_cast<float>(r.width) * m_scale));
    const auto h = static_cast<std::int32_t>(std::ceil(static_cast<float>(r.height) * m_scale));
    if (w <= 0 || h <= 0) {
      continue;
    }
    rects.push_back({
        .x = static_cast<std::int16_t>(std::clamp(x, -32768, 32767)),
        .y = static_cast<std::int16_t>(std::clamp(y, -32768, 32767)),
        .width = static_cast<std::uint16_t>(std::min(w, 65535)),
        .height = static_cast<std::uint16_t>(std::min(h, 65535)),
    });
  }
  xcb_shape_rectangles(
      conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED, m_window, 0, 0,
      static_cast<std::uint32_t>(rects.size()), rects.data()
  );
}

void X11Surface::restack() {
  if (m_window == XCB_WINDOW_NONE) {
    return;
  }
  if (m_config.role == X11SurfaceRole::Normal) {
    return;
  }
  if (m_config.role == X11SurfaceRole::Desktop && m_stackSibling != XCB_WINDOW_NONE) {
    const std::array<std::uint32_t, 2> values = {m_stackSibling, XCB_STACK_MODE_ABOVE};
    xcb_configure_window(
        m_connection.xcb(), m_window, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, values.data()
    );
    return;
  }
  const std::uint32_t mode = m_config.role == X11SurfaceRole::Desktop ? XCB_STACK_MODE_BELOW : XCB_STACK_MODE_ABOVE;
  xcb_configure_window(m_connection.xcb(), m_window, XCB_CONFIG_WINDOW_STACK_MODE, &mode);
}

void X11Surface::applyGeometry() {
  if (m_window == XCB_WINDOW_NONE) {
    return;
  }
  const X11Monitor* monitor = m_connection.findMonitor(m_monitorId);
  if (monitor == nullptr) {
    return;
  }
  m_scale = m_connection.uiScale();
  const PixelGeometry geometry = computeGeometry(*monitor);
  const bool moved = geometry.x != m_geometry.x || geometry.y != m_geometry.y;
  const bool resized = geometry.width != m_geometry.width || geometry.height != m_geometry.height;
  m_geometry = geometry;
  if (moved || resized) {
    const std::array<std::uint32_t, 4> values = {
        static_cast<std::uint32_t>(geometry.x),
        static_cast<std::uint32_t>(geometry.y),
        geometry.width,
        geometry.height,
    };
    xcb_configure_window(
        m_connection.xcb(), m_window,
        XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, values.data()
    );
    if (m_config.role != X11SurfaceRole::Normal) {
      setWindowProperties(); // size hints track the new size
    }
  }
  applyStrut();
  applyInputShape();
  m_connection.flush();
  if (resized) {
    updateLogicalSize(geometry.width, geometry.height);
    if (m_configureCallback) {
      m_configureCallback(m_width, m_height);
    }
    requestUpdate();
  }
}

void X11Surface::updateLogicalSize(std::uint32_t pixelWidth, std::uint32_t pixelHeight) {
  const float scale = m_scale > 0.0F ? m_scale : 1.0F;
  m_width = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(static_cast<float>(pixelWidth) / scale)));
  m_height =
      std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(static_cast<float>(pixelHeight) / scale)));
}

void X11Surface::requestSize(std::uint32_t width, std::uint32_t height) {
  m_config.width = width;
  m_config.height = height;
  applyGeometry();
}

std::pair<std::int32_t, std::int32_t> X11Surface::queryRootPosition() const {
  if (m_window == XCB_WINDOW_NONE) {
    return {m_geometry.x, m_geometry.y};
  }
  xcb_translate_coordinates_reply_t* reply = xcb_translate_coordinates_reply(
      m_connection.xcb(), xcb_translate_coordinates(m_connection.xcb(), m_window, m_connection.root(), 0, 0), nullptr
  );
  if (reply == nullptr) {
    return {m_geometry.x, m_geometry.y};
  }
  const std::pair<std::int32_t, std::int32_t> position{reply->dst_x, reply->dst_y};
  std::free(reply);
  return position;
}

void X11Surface::setTitle(const std::string& title) {
  m_config.title = title;
  if (m_window != XCB_WINDOW_NONE) {
    setWindowProperties();
    m_connection.flush();
  }
}

void X11Surface::setWmClass(const std::string& wmClass) {
  m_config.wmClass = wmClass;
  if (m_window != XCB_WINDOW_NONE) {
    setWindowProperties();
    m_connection.flush();
  }
}

void X11Surface::setAnchorAndSize(std::uint32_t anchor, std::uint32_t width, std::uint32_t height) {
  m_config.anchor = anchor;
  m_config.width = width;
  m_config.height = height;
  applyGeometry();
}

void X11Surface::setMargins(std::int32_t top, std::int32_t right, std::int32_t bottom, std::int32_t left) {
  m_config.marginTop = top;
  m_config.marginRight = right;
  m_config.marginBottom = bottom;
  m_config.marginLeft = left;
  applyGeometry();
}

void X11Surface::setFixedGeometry(std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height) {
  m_fixedGeometry = PixelGeometry{.x = x, .y = y, .width = std::max(width, 1U), .height = std::max(height, 1U)};
  applyGeometry();
}

void X11Surface::setStackAboveSibling(xcb_window_t sibling) {
  m_stackSibling = sibling;
  if (m_window != XCB_WINDOW_NONE) {
    restack();
    m_connection.flush();
  }
}

void X11Surface::reacquireKeyboardGrab() {
  if (m_config.keyboard != X11Keyboard::Exclusive || !m_mapped) {
    return;
  }
  m_keyboardGrabbed = false;
  grabKeyboard();
}

void X11Surface::setExclusiveZone(std::int32_t exclusiveZone) {
  m_config.exclusiveZone = exclusiveZone;
  applyStrut();
  m_connection.flush();
}

void X11Surface::syncMonitor() {
  if (m_window == XCB_WINDOW_NONE) {
    return;
  }
  if (m_connection.findMonitor(m_monitorId) == nullptr) {
    kLog.info("{}: monitor removed, closing", m_config.name);
    close();
    return;
  }
  applyGeometry();
}

void X11Surface::setKeyboardInteractivity(X11Keyboard mode) {
  if (mode == m_config.keyboard) {
    return;
  }
  m_config.keyboard = mode;
  if (m_window == XCB_WINDOW_NONE) {
    return;
  }
  if (mode == X11Keyboard::Exclusive) {
    if (m_mapped) {
      grabKeyboard();
    }
    return;
  }
  releaseKeyboard();
  watchOutsideClicks(mode == X11Keyboard::OnDemand && m_focused);
  if (mode == X11Keyboard::None && m_focused) {
    returnFocus();
  }
}

void X11Surface::setInputRegion(const std::vector<InputRect>& rects) {
  m_inputRegion = rects;
  applyInputShape();
}

void X11Surface::setClickThrough(bool clickThrough) {
  if (m_clickThrough == clickThrough) {
    return;
  }
  m_clickThrough = clickThrough;
  applyInputShape();
}

void X11Surface::setVisible(bool visible) {
  if (m_visible == visible) {
    return;
  }
  m_visible = visible;
  if (m_window == XCB_WINDOW_NONE) {
    return;
  }
  if (visible) {
    xcb_map_window(m_connection.xcb(), m_window);
    restack();
  } else {
    releaseKeyboard();
    if (m_focused) {
      returnFocus();
    }
    xcb_unmap_window(m_connection.xcb(), m_window);
  }
  m_connection.flush();
}

void X11Surface::setCursorShape(std::uint32_t shape) { m_connection.setCursor(m_window, shape); }

bool X11Surface::setRole(X11SurfaceRole role) {
  if (role == m_config.role) {
    return true;
  }
  X11SurfaceConfig next = m_config;
  next.role = role;
  const bool wasOverride = overrideRedirect();
  std::swap(next, m_config);
  const bool willOverride = overrideRedirect();
  if (m_window != XCB_WINDOW_NONE && wasOverride != willOverride) {
    std::swap(next, m_config);
    return false;
  }
  if (m_window != XCB_WINDOW_NONE) {
    setWindowProperties();
    restack();
    m_connection.flush();
  }
  return true;
}

void X11Surface::grabKeyboard() {
  if (m_window == XCB_WINDOW_NONE || m_keyboardGrabbed || m_connection.inputGrabsReserved()) {
    return;
  }
  xcb_connection_t* conn = m_connection.xcb();
  xcb_grab_keyboard_reply_t* reply = xcb_grab_keyboard_reply(
      conn, xcb_grab_keyboard(conn, 1, m_window, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC), nullptr
  );
  const bool ok = reply != nullptr && reply->status == XCB_GRAB_STATUS_SUCCESS;
  std::free(reply);
  if (ok) {
    m_keyboardGrabbed = true;
    m_grabAttempts = 0;
    m_grabRetryTimer.stop();
    if (m_focusCallback) {
      m_focusCallback(true);
    }
    return;
  }
  // Another client (often the WM, briefly) holds a grab; retry for a while.
  if (++m_grabAttempts < kMaxGrabAttempts) {
    m_grabRetryTimer.start(kGrabRetryDelay, [this] { grabKeyboard(); });
  } else {
    kLog.warn("{}: keyboard grab failed after {} attempts", m_config.name, m_grabAttempts);
    m_grabAttempts = 0;
  }
}

void X11Surface::releaseKeyboard() {
  m_grabRetryTimer.stop();
  m_grabAttempts = 0;
  if (!m_keyboardGrabbed) {
    return;
  }
  m_keyboardGrabbed = false;
  if (m_connection.xcb() != nullptr && !m_connection.inputGrabsReserved()) {
    xcb_ungrab_keyboard(m_connection.xcb(), XCB_CURRENT_TIME);
    m_connection.flush();
  }
  if (m_focusCallback) {
    m_focusCallback(false);
  }
}

void X11Surface::takeFocus(std::uint32_t time) {
  if (m_window == XCB_WINDOW_NONE || m_focused) {
    return;
  }
  // Revert to PointerRoot: when the window unmaps, keys go to whatever is under the pointer until the WM focuses a
  // client again (dwm/VXWM do that on the next EnterNotify or click).
  xcb_set_input_focus(m_connection.xcb(), XCB_INPUT_FOCUS_POINTER_ROOT, m_window, time);
  m_connection.flush();
}

void X11Surface::returnFocus() {
  const auto active =
      m_connection.getCardinalProperty(m_connection.root(), m_connection.atom("_NET_ACTIVE_WINDOW"), XCB_ATOM_WINDOW);
  const xcb_window_t target = !active.empty() && active.front() != XCB_WINDOW_NONE
      ? static_cast<xcb_window_t>(active.front())
      : static_cast<xcb_window_t>(XCB_INPUT_FOCUS_POINTER_ROOT);
  xcb_set_input_focus(m_connection.xcb(), XCB_INPUT_FOCUS_POINTER_ROOT, target, XCB_CURRENT_TIME);
  m_connection.flush();
}

void X11Surface::watchOutsideClicks(bool watch) {
  if (!watch) {
    if (m_outsideClickListener != 0) {
      m_connection.removeGlobalButtonListener(m_outsideClickListener);
      m_outsideClickListener = 0;
    }
    return;
  }
  if (m_outsideClickListener != 0) {
    return;
  }
  m_outsideClickListener = m_connection.addGlobalButtonListener([this](std::int32_t x, std::int32_t y) {
    const bool inside = x >= m_geometry.x
        && y >= m_geometry.y
        && x < m_geometry.x + static_cast<std::int32_t>(m_geometry.width)
        && y < m_geometry.y + static_cast<std::int32_t>(m_geometry.height);
    if (!inside && m_focused && m_config.keyboard == X11Keyboard::OnDemand) {
      returnFocus();
    }
  });
}

void X11Surface::close() {
  const bool wasRunning = m_running;
  destroyWindow();
  if (wasRunning && m_closedCallback) {
    m_closedCallback();
  }
}

void X11Surface::destroyWindow() {
  m_frameTimer.stop();
  m_pendingContentTimer.stop();
  watchOutsideClicks(false);
  releaseKeyboard();
  if (m_focused && m_connection.xcb() != nullptr) {
    returnFocus(); // otherwise focus reverts to PointerRoot and the WM's client loses it until the next click
  }
  m_focused = false;
  m_renderTarget.destroy(); // EGL surface before its window
  if (m_window != XCB_WINDOW_NONE) {
    m_connection.unregisterWindow(m_window);
    if (m_connection.xcb() != nullptr) {
      xcb_destroy_window(m_connection.xcb(), m_window);
      m_connection.flush();
    }
    m_window = XCB_WINDOW_NONE;
  }
  m_running = false;
  m_mapped = false;
}

void X11Surface::setRenderContext(RenderContext* context) {
  if (m_renderContext == context) {
    return;
  }
  m_renderContext = context;
  m_renderTarget.destroy();
  if (m_running) {
    (void)ensureRenderTarget();
    requestUpdate();
  }
}

void X11Surface::setSceneRoot(Node* root) {
  if (m_sceneRoot == root) {
    return;
  }
  m_sceneRoot = root;
  if (m_sceneRoot == nullptr) {
    return;
  }
  m_sceneRoot->setInvalidationCallback([this, alive = std::weak_ptr<int>(m_alive)](NodeInvalidation invalidation) {
    // Like the Wayland Surface: ignore only what prepareFrame itself dirties. Invalidations from the animation tick
    // (a Collapsible changing its height) must request the layout pass that follows the tick, or it never runs.
    if (alive.expired() || m_inPrepareFrame || currentUiPhase() != UiPhase::Idle) {
      return;
    }
    if (invalidation == NodeInvalidation::Layout) {
      requestLayout();
    } else {
      requestRedraw();
    }
  });
}

// ── Frame scheduling ─────────────────────────────────────────────────────────

void X11Surface::requestUpdate() {
  m_updateRequested = true;
  m_layoutRequested = true;
  kick();
}

void X11Surface::requestUpdateOnly() {
  m_updateRequested = true;
  kick();
}

void X11Surface::requestLayout() {
  m_layoutRequested = true;
  kick();
}

void X11Surface::requestRedraw() {
  if (m_frameTickCallback) {
    m_nextFrameShouldTick = true;
  }
  m_redrawRequested = true;
  kick();
}

void X11Surface::requestFrameTick() {
  if (!m_running) {
    return;
  }
  m_tickPending = true;
  kick();
}

void X11Surface::renderNow() {
  if (!m_running) {
    return;
  }
  preparePendingFrame();
  (void)render();
}

void X11Surface::kick() {
  // While a frame interval is running, the timer picks the work up; this caps rendering at the refresh rate.
  if (!m_running || m_workQueued || m_inFrame || m_frameTimer.active()) {
    return;
  }
  if (!m_lastFrameAt.has_value() || !m_animationManager || !m_animationManager->hasActive()) {
    // Anchor the animation clock so the first tick after idling gets a real delta.
    m_lastFrameAt = std::chrono::steady_clock::now();
  }
  m_workQueued = true;
  DeferredCall::callLater([this, alive = std::weak_ptr<int>(m_alive)] {
    if (!alive.expired()) {
      processWork(false);
    }
  });
}

std::chrono::milliseconds X11Surface::frameInterval() const {
  double hz = 60.0;
  if (const X11Monitor* monitor = m_connection.findMonitor(m_monitorId);
      monitor != nullptr && monitor->refreshHz > 1.0) {
    hz = monitor->refreshHz;
  }
  return std::chrono::milliseconds(std::max<long>(1, std::lround(1000.0 / hz)));
}

void X11Surface::armFrameTimer() {
  if (!m_running) {
    return;
  }
  m_frameTimer.start(frameInterval(), [this] {
    if (m_frameDonePending) {
      m_frameDonePending = false;
      if (m_frameDoneCallback) {
        m_frameDoneCallback(); // must not destroy this surface synchronously
      }
    }
    processWork(true);
  });
}

void X11Surface::processWork(bool fromFrameTimer) {
  if (!fromFrameTimer) {
    m_workQueued = false;
  }
  if (!m_running) {
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  float deltaMs = 0.0F;
  if (m_lastFrameAt.has_value()) {
    deltaMs = std::chrono::duration<float, std::milli>(now - *m_lastFrameAt).count();
  }

  const bool animating = m_animationManager != nullptr && m_animationManager->hasActive();
  const bool runTick = m_tickPending || (fromFrameTimer && (m_nextFrameShouldTick || animating));
  m_tickPending = false;
  if (fromFrameTimer) {
    m_nextFrameShouldTick = false;
  }

  m_inFrame = true;
  if (runTick) {
    m_lastFrameAt = now;
    if (m_animationManager != nullptr) {
      m_animationManager->tick(deltaMs);
    }
    if (m_frameTickCallback && ensureRenderTarget()) {
      m_frameTickCallback(deltaMs);
    }
    if (m_updateCallback) {
      m_updateCallback();
    }
  }
  m_inFrame = false;

  preparePendingFrame();

  // Unmapped windows don't draw; MapNotify requests the next frame.
  if (!m_mapped) {
    return;
  }
  const bool invalidated = m_sceneRoot != nullptr && (m_sceneRoot->paintDirty() || m_sceneRoot->layoutDirty());
  if (m_redrawRequested || invalidated) {
    // Like a Wayland frame callback: the next frame starts no earlier than one refresh interval from now.
    if (render()) {
      armFrameTimer();
    }
  } else if (m_animationManager != nullptr && m_animationManager->hasActive()) {
    armFrameTimer();
  }
}

void X11Surface::preparePendingFrame() {
  if (!m_prepareFrameCallback || (!m_updateRequested && !m_layoutRequested)) {
    m_updateRequested = false;
    m_layoutRequested = false;
    return;
  }
  if (!ensureRenderTarget()) {
    return;
  }
  UiPhaseScope preparePhase(UiPhase::PrepareFrame);
  const bool needsUpdate = m_updateRequested;
  const bool needsLayout = m_layoutRequested;
  m_updateRequested = false;
  m_layoutRequested = false;
  m_inFrame = true;
  m_inPrepareFrame = true;
  const auto start = std::chrono::steady_clock::now();
  m_prepareFrameCallback(needsUpdate, needsLayout);
  m_inPrepareFrame = false;
  m_inFrame = false;
  if (const float ms = elapsedMs(start); ms >= 8.0F) {
    kLog.debug("{}: prepareFrame took {:.1F}ms", m_config.name, ms);
  }
}

bool X11Surface::ensureRenderTarget() {
  if (m_renderContext == nullptr) {
    return true;
  }
  if (m_window == XCB_WINDOW_NONE || m_width == 0 || m_height == 0) {
    return false;
  }
  if (m_renderTarget.surfaceTarget() == nullptr) {
    m_renderTarget.create(NativeWindowHandle::x11(m_window), *m_renderContext);
  }
  m_renderTarget.setContentScale(m_scale);
  m_renderTarget.setLogicalSize(m_width, m_height);
  if (m_renderTarget.bufferWidth() != m_geometry.width
      || m_renderTarget.bufferHeight() != m_geometry.height
      || !m_renderTarget.isReady()) {
    m_renderTarget.resize(m_geometry.width, m_geometry.height);
  }
  return m_renderTarget.isReady();
}

bool X11Surface::holdForPendingContent() {
  if (!m_holdFirstFrameForPendingContent
      || (!subtreeHasPendingContent(m_sceneRoot) && !subtreeHasPendingContent(m_overlayNode))) {
    return false;
  }
  const auto now = std::chrono::steady_clock::now();
  if (!m_pendingContentDeadline.has_value()) {
    m_pendingContentDeadline = now + kPendingContentHold;
  }
  if (now >= *m_pendingContentDeadline) {
    return false;
  }
  if (!m_pendingContentTimer.active()) {
    m_pendingContentTimer.startRepeating(kPendingContentPoll, [this] { requestRedraw(); });
  }
  return true;
}

bool X11Surface::render() {
  if (m_renderContext == nullptr || !m_mapped || !ensureRenderTarget()) {
    return false;
  }
  if (m_firstFrameGate) {
    if (!m_firstFrameGate()) {
      return false; // the owner requests a redraw once its content is ready
    }
    m_firstFrameGate = nullptr;
  }
  if (!m_firstFrameRendered && holdForPendingContent()) {
    return true; // retried on the next frame, bounded by kPendingContentHold
  }
  m_firstFrameRendered = true;
  m_pendingContentTimer.stop();

  const auto start = std::chrono::steady_clock::now();
  m_renderContext->renderScene(m_renderTarget, m_sceneRoot, m_overlayNode);
  ++m_renderCount;
  m_frameDonePending = true;
  if (const float ms = elapsedMs(start); ms >= 8.0F) {
    kLog.debug("{}: render took {:.1F}ms ({}x{} px)", m_config.name, ms, m_geometry.width, m_geometry.height);
  }
  if (m_sceneRoot != nullptr) {
    m_sceneRoot->clearDirty();
  }
  m_redrawRequested = false;
  return true;
}

// ── X11 events ───────────────────────────────────────────────────────────────

void X11Surface::onX11Expose() { requestRedraw(); }

void X11Surface::onX11Configure(std::int32_t /*x*/, std::int32_t /*y*/, std::uint32_t width, std::uint32_t height) {
  // Normal windows are sized by the WM; shell windows only change size through applyGeometry().
  if (width == m_geometry.width && height == m_geometry.height) {
    return;
  }
  m_geometry.width = width;
  m_geometry.height = height;
  updateLogicalSize(width, height);
  if (m_configureCallback) {
    m_configureCallback(m_width, m_height);
  }
  requestUpdate();
}

void X11Surface::onX11MapState(bool mapped) {
  m_mapped = mapped;
  kLog.debug("{}: window 0x{:x} {}", m_config.name, m_window, mapped ? "mapped" : "unmapped");
  if (mapped) {
    if (m_config.keyboard == X11Keyboard::Exclusive) {
      grabKeyboard();
    }
    requestRedraw();
  } else {
    releaseKeyboard();
  }
}

void X11Surface::onX11Pointer(const PointerEvent& event) {
  if (event.type == PointerEvent::Type::Button && event.pressed && m_config.keyboard == X11Keyboard::OnDemand) {
    takeFocus(event.time);
  }
  if (!m_pointerCallback) {
    return;
  }
  PointerEvent logical = event;
  const double scale = m_scale > 0.0F ? m_scale : 1.0;
  logical.sx = event.sx / scale;
  logical.sy = event.sy / scale;
  m_pointerCallback(logical);
}

void X11Surface::onX11Key(const KeyboardEvent& event) {
  if (m_keyboardCallback) {
    m_keyboardCallback(event);
  }
}

void X11Surface::onX11Focus(bool focused) {
  m_focused = focused;
  watchOutsideClicks(focused && m_config.keyboard == X11Keyboard::OnDemand);
  if (m_focusCallback && !m_keyboardGrabbed) {
    m_focusCallback(focused);
  }
}

void X11Surface::onX11CloseRequest() {
  if (m_closeRequestCallback) {
    m_closeRequestCallback();
  }
}

void X11Surface::setMinSize(std::uint32_t width, std::uint32_t height) {
  m_minWidth = width;
  m_minHeight = height;
  if (m_window != XCB_WINDOW_NONE && m_config.role == X11SurfaceRole::Normal) {
    setWindowProperties();
    m_connection.flush();
  }
}

void X11Surface::beginMove(std::uint32_t button) {
  if (m_window == XCB_WINDOW_NONE || m_config.role != X11SurfaceRole::Normal) {
    return;
  }
  xcb_query_pointer_reply_t* pointer =
      xcb_query_pointer_reply(m_connection.xcb(), xcb_query_pointer(m_connection.xcb(), m_connection.root()), nullptr);
  if (pointer == nullptr) {
    return;
  }
  const std::int32_t rootX = pointer->root_x;
  const std::int32_t rootY = pointer->root_y;
  std::free(pointer);
  // The window manager grabs the pointer for the move; our own implicit grab from the press must end first.
  xcb_ungrab_pointer(m_connection.xcb(), XCB_CURRENT_TIME);
  constexpr std::uint32_t kMoveResizeMove = 8;
  xcb_client_message_event_t event{};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.format = 32;
  event.window = m_window;
  event.type = m_connection.atom("_NET_WM_MOVERESIZE");
  event.data.data32[0] = static_cast<std::uint32_t>(rootX);
  event.data.data32[1] = static_cast<std::uint32_t>(rootY);
  event.data.data32[2] = kMoveResizeMove;
  event.data.data32[3] = button;
  event.data.data32[4] = 1; // source: application
  xcb_send_event(
      m_connection.xcb(), 0, m_connection.root(),
      XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, reinterpret_cast<const char*>(&event)
  );
  m_connection.flush();
}

void X11Surface::onX11Destroyed() {
  // Destroyed behind our back (server reset, killclient): forget the id without touching it again.
  m_renderTarget.destroy();
  m_connection.unregisterWindow(m_window);
  m_window = XCB_WINDOW_NONE;
  const bool wasRunning = m_running;
  m_running = false;
  m_mapped = false;
  m_frameTimer.stop();
  if (wasRunning && m_closedCallback) {
    m_closedCallback();
  }
}
