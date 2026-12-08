#include "x11/x11_connection.h"

#include "core/application_identity.h"
#include "core/deferred_call.h"
#include "core/input/key_modifiers.h"
#include "core/log.h"

#include <X11/Xlib-xcb.h>
#include <X11/Xlib.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <xcb/composite.h>
#include <xcb/dpms.h>
#include <xcb/randr.h>
#include <xcb/shape.h>
#include <xcb/sync.h>
#include <xcb/xcb_cursor.h>
#include <xcb/xfixes.h>
#include <xcb/xinput.h>
#include <xcb/xtest.h>
#define explicit explicit_ // xcb/xkb.h uses `explicit` as a field name
#include <xcb/xkb.h>
#undef explicit
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon-x11.h>
#include <xkbcommon/xkbcommon.h>

namespace {

  constexpr Logger kLog("x11");

  // Linux input-event-codes.h values, without pulling in the kernel header.
  constexpr std::uint32_t kBtnLeft = 0x110;
  constexpr std::uint32_t kBtnRight = 0x111;
  constexpr std::uint32_t kBtnMiddle = 0x112;
  constexpr std::uint32_t kBtnSide = 0x113;
  constexpr std::uint32_t kBtnExtra = 0x114;

  // wl_pointer axis values carried by PointerEvent.
  constexpr std::uint32_t kAxisVertical = 0;
  constexpr std::uint32_t kAxisHorizontal = 1;
  constexpr std::uint32_t kAxisSourceWheel = 0;
  constexpr std::uint32_t kAxisSourceContinuous = 2;
  // Matches WaylandSeat's legacy wheel normalisation: one notch = 15 axis units.
  constexpr double kAxisUnitsPerStep = 15.0;

  template <typename T> struct FreeDeleter {
    void operator()(T* ptr) const noexcept { std::free(ptr); }
  };
  template <typename T> using XcbReply = std::unique_ptr<T, FreeDeleter<T>>;

  std::uint32_t linuxButton(std::uint32_t xButton) {
    switch (xButton) {
    case 1:
      return kBtnLeft;
    case 2:
      return kBtnMiddle;
    case 3:
      return kBtnRight;
    case 8:
      return kBtnSide;
    case 9:
      return kBtnExtra;
    default:
      return 0;
    }
  }

  double fp1616(std::int32_t value) { return static_cast<double>(value) / 65536.0; }
  double fp3232(const xcb_input_fp3232_t& value) {
    return static_cast<double>(value.integral) + static_cast<double>(value.frac) / 4294967296.0;
  }

  // Cursor theme names for wp_cursor_shape_device_v1 shapes: CSS name first, legacy X name second.
  std::array<const char*, 2> cursorNames(std::uint32_t shape) {
    switch (shape) {
    case 2:
      return {"context-menu", "left_ptr"};
    case 3:
      return {"help", "question_arrow"};
    case 4:
      return {"pointer", "hand2"};
    case 5:
      return {"progress", "left_ptr_watch"};
    case 6:
      return {"wait", "watch"};
    case 7:
      return {"cell", "plus"};
    case 8:
      return {"crosshair", "cross"};
    case 9:
      return {"text", "xterm"};
    case 10:
      return {"vertical-text", "xterm"};
    case 11:
      return {"alias", "dnd-link"};
    case 12:
      return {"copy", "dnd-copy"};
    case 13:
      return {"move", "fleur"};
    case 14:
      return {"no-drop", "dnd-none"};
    case 15:
      return {"not-allowed", "crossed_circle"};
    case 16:
      return {"grab", "openhand"};
    case 17:
      return {"grabbing", "closedhand"};
    case 18:
      return {"e-resize", "right_side"};
    case 19:
      return {"n-resize", "top_side"};
    case 20:
      return {"ne-resize", "top_right_corner"};
    case 21:
      return {"nw-resize", "top_left_corner"};
    case 22:
      return {"s-resize", "bottom_side"};
    case 23:
      return {"se-resize", "bottom_right_corner"};
    case 24:
      return {"sw-resize", "bottom_left_corner"};
    case 25:
      return {"w-resize", "left_side"};
    case 26:
      return {"ew-resize", "sb_h_double_arrow"};
    case 27:
      return {"ns-resize", "sb_v_double_arrow"};
    case 28:
      return {"nesw-resize", "fd_double_arrow"};
    case 29:
      return {"nwse-resize", "bd_double_arrow"};
    case 30:
      return {"col-resize", "sb_h_double_arrow"};
    case 31:
      return {"row-resize", "sb_v_double_arrow"};
    case 32:
      return {"all-scroll", "fleur"};
    case 33:
      return {"zoom-in", "left_ptr"};
    case 34:
      return {"zoom-out", "left_ptr"};
    default:
      return {"default", "left_ptr"};
    }
  }

  int xlibErrorHandler(Display* /*display*/, XErrorEvent* event) {
    kLog.debug(
        "Xlib error {} (request {}.{}, resource 0x{:x})", static_cast<int>(event->error_code),
        static_cast<int>(event->request_code), static_cast<int>(event->minor_code), event->resourceid
    );
    return 0;
  }

  constexpr std::array<const char*, 41> kCommonAtoms = {
      "UTF8_STRING",
      "WM_PROTOCOLS",
      "_NET_WM_MOVERESIZE",
      "WM_DELETE_WINDOW",
      "WM_STATE",
      "_NET_SUPPORTED",
      "_NET_SUPPORTING_WM_CHECK",
      "_NET_WM_NAME",
      "_NET_WM_PID",
      "_NET_WM_WINDOW_TYPE",
      "_NET_WM_WINDOW_TYPE_DOCK",
      "_NET_WM_WINDOW_TYPE_DESKTOP",
      "_NET_WM_WINDOW_TYPE_NORMAL",
      "_NET_WM_WINDOW_TYPE_NOTIFICATION",
      "_NET_WM_WINDOW_TYPE_POPUP_MENU",
      "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU",
      "_NET_WM_WINDOW_TYPE_TOOLTIP",
      "_NET_WM_WINDOW_TYPE_UTILITY",
      "_NET_WM_STATE",
      "_NET_WM_STATE_ABOVE",
      "_NET_WM_STATE_BELOW",
      "_NET_WM_STATE_STICKY",
      "_NET_WM_STATE_SKIP_TASKBAR",
      "_NET_WM_STATE_SKIP_PAGER",
      "_NET_WM_STATE_FULLSCREEN",
      "_NET_WM_STATE_HIDDEN",
      "_NET_WM_DESKTOP",
      "_NET_WM_STRUT",
      "_NET_WM_STRUT_PARTIAL",
      "_NET_WM_ICON",
      "_NET_ACTIVE_WINDOW",
      "_NET_CLIENT_LIST",
      "_NET_CLIENT_LIST_STACKING",
      "_NET_CURRENT_DESKTOP",
      "_NET_NUMBER_OF_DESKTOPS",
      "_NET_DESKTOP_NAMES",
      "_NET_WM_BYPASS_COMPOSITOR",
      "_MOTIF_WM_HINTS",
      "RESOURCE_MANAGER",
      "_VXWM_MONITORS",
      "_VXWM_COMMAND",
  };

} // namespace

X11Connection::X11Connection() = default;

X11Connection::~X11Connection() { disconnect(); }

bool X11Connection::connect(const char* displayName, std::string& error) {
  if (m_xcb != nullptr) {
    return true;
  }

  // Two connections. The Xlib display exists only for EGL (EGL_PLATFORM_X11_KHR needs one); its driver may read that
  // socket from its own threads, which would pull our events into XCB's queue without the fd ever turning readable
  // for the main loop. Everything else (windows, input, properties) uses a separate XCB connection that only this
  // class reads. X resources are server-side, so EGL can use the windows created here (see sync()).
  XInitThreads();
  m_display = XOpenDisplay(displayName);
  if (m_display == nullptr) {
    const char* name = displayName != nullptr ? displayName : std::getenv("DISPLAY");
    error = std::format("cannot open X display \"{}\"", name != nullptr ? name : "");
    return false;
  }
  XSetErrorHandler(xlibErrorHandler);
  int screenNumber = 0;
  m_xcb = xcb_connect(displayName, &screenNumber);
  if (m_xcb == nullptr || xcb_connection_has_error(m_xcb) != 0) {
    error = "cannot open an XCB connection to the X display";
    disconnect();
    return false;
  }

  m_screenNumber = screenNumber;
  auto it = xcb_setup_roots_iterator(xcb_get_setup(m_xcb));
  for (int i = 0; i < m_screenNumber && it.rem > 0; ++i) {
    xcb_screen_next(&it);
  }
  m_screen = it.data;
  if (m_screen == nullptr) {
    error = "X display has no screen";
    disconnect();
    return false;
  }

  initAtomCache();
  if (!initExtensions(error)) {
    disconnect();
    return false;
  }
  initVisuals();
  initUiScale();
  initKeyboard();
  initCompositorWatch();

  const std::uint32_t rootMask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
  xcb_change_window_attributes(m_xcb, root(), XCB_CW_EVENT_MASK, &rootMask);
  if (m_ext.randr) {
    xcb_randr_select_input(
        m_xcb, root(),
        XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE
    );
  }
  if (m_ext.xinput2) {
    selectRootXInputEvents();
    queryScrollValuators();
  }
  if (xcb_cursor_context_new(m_xcb, m_screen, &m_cursorContext) < 0) {
    m_cursorContext = nullptr;
    kLog.warn("xcb-cursor unavailable; using the server's default cursor");
  }

  refreshMonitors();
  flush();

  kLog.info(
      "connected to X display (screen {}, {}x{}, {} monitor(s), wm=\"{}\", compositor={}, scale={:.2F})",
      m_screenNumber, screenWidth(), screenHeight(), m_monitors.size(), windowManagerName(),
      m_compositorRunning ? "yes" : "no", m_uiScale
  );
  return true;
}

void X11Connection::disconnect() {
  for (auto* event : m_queued) {
    std::free(event);
  }
  m_queued.clear();
  if (m_composeState != nullptr) {
    xkb_compose_state_unref(m_composeState);
    m_composeState = nullptr;
  }
  if (m_composeTable != nullptr) {
    xkb_compose_table_unref(m_composeTable);
    m_composeTable = nullptr;
  }
  if (m_xkbState != nullptr) {
    xkb_state_unref(m_xkbState);
    m_xkbState = nullptr;
  }
  if (m_xkbKeymap != nullptr) {
    xkb_keymap_unref(m_xkbKeymap);
    m_xkbKeymap = nullptr;
  }
  if (m_xkbContext != nullptr) {
    xkb_context_unref(m_xkbContext);
    m_xkbContext = nullptr;
  }
  if (m_xcb != nullptr) {
    for (const auto& [shape, cursor] : m_cursors) {
      if (cursor != XCB_CURSOR_NONE) {
        xcb_free_cursor(m_xcb, cursor);
      }
    }
    for (const auto& [visual, colormap] : m_colormaps) {
      if (m_screen == nullptr || colormap != m_screen->default_colormap) {
        xcb_free_colormap(m_xcb, colormap);
      }
    }
  }
  m_cursors.clear();
  m_colormaps.clear();
  if (m_cursorContext != nullptr) {
    xcb_cursor_context_free(m_cursorContext);
    m_cursorContext = nullptr;
  }
  if (m_xcb != nullptr) {
    xcb_disconnect(m_xcb);
  }
  if (m_display != nullptr) {
    XCloseDisplay(m_display);
  }
  m_display = nullptr;
  m_xcb = nullptr;
  m_screen = nullptr;
  m_sinks.clear();
  m_monitors.clear();
}

xcb_window_t X11Connection::root() const noexcept {
  return m_screen != nullptr ? m_screen->root : static_cast<xcb_window_t>(XCB_WINDOW_NONE);
}

std::uint32_t X11Connection::screenWidth() const noexcept {
  return m_screen != nullptr ? m_screen->width_in_pixels : 0;
}

std::uint32_t X11Connection::screenHeight() const noexcept {
  return m_screen != nullptr ? m_screen->height_in_pixels : 0;
}

void X11Connection::initAtomCache() {
  std::array<xcb_intern_atom_cookie_t, kCommonAtoms.size()> cookies{};
  for (std::size_t i = 0; i < kCommonAtoms.size(); ++i) {
    cookies[i] = xcb_intern_atom(m_xcb, 0, static_cast<std::uint16_t>(std::strlen(kCommonAtoms[i])), kCommonAtoms[i]);
  }
  for (std::size_t i = 0; i < kCommonAtoms.size(); ++i) {
    XcbReply<xcb_intern_atom_reply_t> reply(xcb_intern_atom_reply(m_xcb, cookies[i], nullptr));
    if (reply != nullptr) {
      m_atoms.emplace(kCommonAtoms[i], reply->atom);
    }
  }
}

xcb_atom_t X11Connection::atom(std::string_view name) {
  if (m_xcb == nullptr) {
    return XCB_ATOM_NONE;
  }
  const std::string key(name);
  if (const auto it = m_atoms.find(key); it != m_atoms.end()) {
    return it->second;
  }
  XcbReply<xcb_intern_atom_reply_t> reply(xcb_intern_atom_reply(
      m_xcb, xcb_intern_atom(m_xcb, 0, static_cast<std::uint16_t>(key.size()), key.c_str()), nullptr
  ));
  const xcb_atom_t value = reply != nullptr ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
  m_atoms.emplace(key, value);
  return value;
}

std::string X11Connection::atomName(xcb_atom_t atom) const {
  if (m_xcb == nullptr || atom == XCB_ATOM_NONE) {
    return {};
  }
  XcbReply<xcb_get_atom_name_reply_t> reply(xcb_get_atom_name_reply(m_xcb, xcb_get_atom_name(m_xcb, atom), nullptr));
  if (reply == nullptr) {
    return {};
  }
  return {xcb_get_atom_name_name(reply.get()), static_cast<std::size_t>(xcb_get_atom_name_name_length(reply.get()))};
}

bool X11Connection::initExtensions(std::string& error) {
  // Prefetch so the version queries below don't each stall on QueryExtension.
  xcb_prefetch_extension_data(m_xcb, &xcb_randr_id);
  xcb_prefetch_extension_data(m_xcb, &xcb_xfixes_id);
  xcb_prefetch_extension_data(m_xcb, &xcb_input_id);
  xcb_prefetch_extension_data(m_xcb, &xcb_composite_id);
  xcb_prefetch_extension_data(m_xcb, &xcb_shape_id);

  if (const auto* data = xcb_get_extension_data(m_xcb, &xcb_randr_id); data != nullptr && data->present != 0) {
    XcbReply<xcb_randr_query_version_reply_t> v(
        xcb_randr_query_version_reply(m_xcb, xcb_randr_query_version(m_xcb, 1, 5), nullptr)
    );
    m_ext.randr = v != nullptr && (v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 5));
    m_ext.randrEventBase = data->first_event;
  }
  if (const auto* data = xcb_get_extension_data(m_xcb, &xcb_xfixes_id); data != nullptr && data->present != 0) {
    XcbReply<xcb_xfixes_query_version_reply_t> v(
        xcb_xfixes_query_version_reply(m_xcb, xcb_xfixes_query_version(m_xcb, 5, 0), nullptr)
    );
    m_ext.xfixes = v != nullptr && v->major_version >= 2;
    m_ext.xfixesEventBase = data->first_event;
  }
  if (const auto* data = xcb_get_extension_data(m_xcb, &xcb_input_id); data != nullptr && data->present != 0) {
    XcbReply<xcb_input_xi_query_version_reply_t> v(
        xcb_input_xi_query_version_reply(m_xcb, xcb_input_xi_query_version(m_xcb, 2, 2), nullptr)
    );
    m_ext.xinput2 = v != nullptr && (v->major_version > 2 || (v->major_version == 2 && v->minor_version >= 2));
    m_ext.xinputOpcode = data->major_opcode;
  }
  if (const auto* data = xcb_get_extension_data(m_xcb, &xcb_composite_id); data != nullptr && data->present != 0) {
    XcbReply<xcb_composite_query_version_reply_t> v(
        xcb_composite_query_version_reply(m_xcb, xcb_composite_query_version(m_xcb, 0, 4), nullptr)
    );
    m_ext.composite = v != nullptr && (v->major_version > 0 || v->minor_version >= 4);
  }
  if (const auto* data = xcb_get_extension_data(m_xcb, &xcb_shape_id); data != nullptr && data->present != 0) {
    XcbReply<xcb_shape_query_version_reply_t> v(
        xcb_shape_query_version_reply(m_xcb, xcb_shape_query_version(m_xcb), nullptr)
    );
    m_ext.shape = v != nullptr && (v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 1));
  }

  std::uint16_t xkbMajor = 0;
  std::uint16_t xkbMinor = 0;
  std::uint8_t xkbBaseError = 0;
  m_ext.xkb = xkb_x11_setup_xkb_extension(
                  m_xcb, XKB_X11_MIN_MAJOR_XKB_VERSION, XKB_X11_MIN_MINOR_XKB_VERSION,
                  XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, &xkbMajor, &xkbMinor, &m_ext.xkbEventBase, &xkbBaseError
              )
      == 1;

  if (!m_ext.xkb) {
    error = "the X server lacks the XKB extension";
    return false;
  }
  kLog.info(
      "X extensions: RandR1.5={} XInput2.2={} XFixes={} Composite={} Shape={} XKB={}", m_ext.randr, m_ext.xinput2,
      m_ext.xfixes, m_ext.composite, m_ext.shape, m_ext.xkb
  );
  return true;
}

void X11Connection::initVisuals() {
  for (auto depthIt = xcb_screen_allowed_depths_iterator(m_screen); depthIt.rem > 0; xcb_depth_next(&depthIt)) {
    const xcb_depth_t* depth = depthIt.data;
    for (auto visualIt = xcb_depth_visuals_iterator(depth); visualIt.rem > 0; xcb_visualtype_next(&visualIt)) {
      const xcb_visualtype_t* visual = visualIt.data;
      m_visualDepths[visual->visual_id] = depth->depth;
      if (depth->depth == 32
          && visual->_class == XCB_VISUAL_CLASS_TRUE_COLOR
          && visual->red_mask == 0xff0000
          && visual->green_mask == 0x00ff00
          && visual->blue_mask == 0x0000ff) {
        m_argbVisuals.push_back(visual->visual_id);
      }
    }
  }
  if (m_argbVisuals.empty()) {
    kLog.warn("no 32-bit ARGB visual; shell windows will be opaque");
  }
}

NativeDisplayHandle X11Connection::nativeDisplayHandle() const {
  return NativeDisplayHandle{
      .platform = NativePlatform::X11,
      .x11Display = m_display,
      .x11Screen = m_screenNumber,
      .acceptX11Visual = [this](std::uint32_t visualId) { return isArgbVisual(visualId); },
  };
}

std::uint32_t X11Connection::renderVisual() const noexcept {
  if (m_renderVisual != 0 && m_visualDepths.contains(m_renderVisual)) {
    return m_renderVisual;
  }
  return m_screen != nullptr ? m_screen->root_visual : 0;
}

bool X11Connection::isArgbVisual(std::uint32_t visualId) const noexcept {
  return std::ranges::find(m_argbVisuals, visualId) != m_argbVisuals.end();
}

std::uint8_t X11Connection::visualDepth(std::uint32_t visualId) const noexcept {
  const auto it = m_visualDepths.find(visualId);
  return it != m_visualDepths.end() ? it->second : 0;
}

xcb_colormap_t X11Connection::colormapFor(std::uint32_t visualId) {
  if (m_screen == nullptr) {
    return XCB_COLORMAP_NONE;
  }
  if (visualId == m_screen->root_visual) {
    return m_screen->default_colormap;
  }
  if (const auto it = m_colormaps.find(visualId); it != m_colormaps.end()) {
    return it->second;
  }
  const xcb_colormap_t colormap = xcb_generate_id(m_xcb);
  xcb_create_colormap(m_xcb, XCB_COLORMAP_ALLOC_NONE, colormap, root(), visualId);
  m_colormaps.emplace(visualId, colormap);
  return colormap;
}

void X11Connection::initUiScale() {
  m_uiScale = 1.0F;
  if (const char* env = std::getenv(applicationEnvVar("X11_SCALE").c_str()); env != nullptr && *env != '\0') {
    const float value = std::strtof(env, nullptr);
    if (value >= 0.5F && value <= 4.0F) {
      m_uiScale = value;
      return;
    }
  }
  const auto resources = getStringProperty(root(), atom("RESOURCE_MANAGER"));
  if (!resources.has_value()) {
    return;
  }
  // "Xft.dpi:\t120\n" among other X resources.
  const std::string_view text = *resources;
  const auto pos = text.find("Xft.dpi:");
  if (pos == std::string_view::npos) {
    return;
  }
  std::string_view rest = text.substr(pos + 8);
  while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
    rest.remove_prefix(1);
  }
  const float dpi = std::strtof(std::string(rest.substr(0, rest.find('\n'))).c_str(), nullptr);
  if (dpi >= 48.0F && dpi <= 384.0F) {
    m_uiScale = dpi / 96.0F;
  }
}

void X11Connection::initKeyboard() {
  m_xkbContext = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (m_xkbContext == nullptr) {
    kLog.warn("xkb_context_new failed; keyboard input disabled");
    return;
  }
  m_coreKeyboardId = xkb_x11_get_core_keyboard_device_id(m_xcb);
  if (m_coreKeyboardId < 0) {
    kLog.warn("no XKB core keyboard device; keyboard input disabled");
    return;
  }
  reloadKeymap();

  constexpr std::uint16_t kEvents =
      XCB_XKB_EVENT_TYPE_NEW_KEYBOARD_NOTIFY | XCB_XKB_EVENT_TYPE_MAP_NOTIFY | XCB_XKB_EVENT_TYPE_STATE_NOTIFY;
  constexpr std::uint16_t kMapParts = XCB_XKB_MAP_PART_KEY_TYPES
      | XCB_XKB_MAP_PART_KEY_SYMS
      | XCB_XKB_MAP_PART_MODIFIER_MAP
      | XCB_XKB_MAP_PART_EXPLICIT_COMPONENTS
      | XCB_XKB_MAP_PART_KEY_ACTIONS
      | XCB_XKB_MAP_PART_VIRTUAL_MODS
      | XCB_XKB_MAP_PART_VIRTUAL_MOD_MAP;
  constexpr std::uint16_t kStateParts = XCB_XKB_STATE_PART_MODIFIER_BASE
      | XCB_XKB_STATE_PART_MODIFIER_LATCH
      | XCB_XKB_STATE_PART_MODIFIER_LOCK
      | XCB_XKB_STATE_PART_GROUP_BASE
      | XCB_XKB_STATE_PART_GROUP_LATCH
      | XCB_XKB_STATE_PART_GROUP_LOCK;
  xcb_xkb_select_events_details_t details{};
  details.affectNewKeyboard = XCB_XKB_NKN_DETAIL_KEYCODES;
  details.newKeyboardDetails = XCB_XKB_NKN_DETAIL_KEYCODES;
  details.affectState = kStateParts;
  details.stateDetails = kStateParts;
  xcb_xkb_select_events_aux(
      m_xcb, static_cast<xcb_xkb_device_spec_t>(m_coreKeyboardId), kEvents, 0, 0, kMapParts, kMapParts, &details
  );

  // Detectable auto-repeat: held keys send repeated presses without synthetic releases.
  XcbReply<xcb_xkb_per_client_flags_reply_t> flags(xcb_xkb_per_client_flags_reply(
      m_xcb,
      xcb_xkb_per_client_flags(
          m_xcb, XCB_XKB_ID_USE_CORE_KBD, XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT,
          XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT, 0, 0, 0
      ),
      nullptr
  ));
  if (flags == nullptr || (flags->value & XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT) == 0) {
    kLog.debug("detectable auto-repeat unsupported; repeats arrive as release/press pairs");
  }

  const char* locale = std::setlocale(LC_CTYPE, nullptr);
  m_composeTable =
      xkb_compose_table_new_from_locale(m_xkbContext, locale != nullptr ? locale : "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
  if (m_composeTable != nullptr) {
    m_composeState = xkb_compose_state_new(m_composeTable, XKB_COMPOSE_STATE_NO_FLAGS);
  }
}

void X11Connection::reloadKeymap() {
  xkb_keymap* keymap =
      xkb_x11_keymap_new_from_device(m_xkbContext, m_xcb, m_coreKeyboardId, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (keymap == nullptr) {
    kLog.warn("failed to load the X keymap");
    return;
  }
  xkb_state* state = xkb_x11_state_new_from_device(keymap, m_xcb, m_coreKeyboardId);
  if (state == nullptr) {
    xkb_keymap_unref(keymap);
    kLog.warn("failed to load the X keyboard state");
    return;
  }
  if (m_xkbState != nullptr) {
    xkb_state_unref(m_xkbState);
  }
  if (m_xkbKeymap != nullptr) {
    xkb_keymap_unref(m_xkbKeymap);
  }
  m_xkbKeymap = keymap;
  m_xkbState = state;
  m_keysDown.assign(256, false);
}

std::uint32_t X11Connection::keyModifiers() const noexcept {
  if (m_xkbState == nullptr) {
    return 0;
  }
  std::uint32_t mods = 0;
  if (xkb_state_mod_name_is_active(m_xkbState, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) {
    mods |= KeyMod::Shift;
  }
  if (xkb_state_mod_name_is_active(m_xkbState, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) {
    mods |= KeyMod::Ctrl;
  }
  if (xkb_state_mod_name_is_active(m_xkbState, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0) {
    mods |= KeyMod::Alt;
  }
  if (xkb_state_mod_name_is_active(m_xkbState, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) {
    mods |= KeyMod::Super;
  }
  return mods;
}

bool X11Connection::initSync() {
  if (m_syncState != 0) {
    return m_syncState > 0;
  }
  m_syncState = -1;
  if (m_xcb == nullptr) {
    return false;
  }
  const xcb_query_extension_reply_t* extension = xcb_get_extension_data(m_xcb, &xcb_sync_id);
  if (extension == nullptr || extension->present == 0) {
    kLog.info("X SYNC extension missing: idle detection unavailable");
    return false;
  }
  XcbReply<xcb_sync_initialize_reply_t> version(
      xcb_sync_initialize_reply(m_xcb, xcb_sync_initialize(m_xcb, 3, 1), nullptr)
  );
  XcbReply<xcb_sync_list_system_counters_reply_t> counters(
      xcb_sync_list_system_counters_reply(m_xcb, xcb_sync_list_system_counters(m_xcb), nullptr)
  );
  if (!version || !counters) {
    return false;
  }
  // Walk the SYSTEMCOUNTER list by hand: each entry is counter(4) resolution(8) name_len(2) name, padded to 4 bytes.
  // (The generated xcb iterator mis-steps over the padding on some libxcb versions.)
  const auto* cursor =
      reinterpret_cast<const std::uint8_t*>(xcb_sync_list_system_counters_counters_iterator(counters.get()).data);
  const auto* end = reinterpret_cast<const std::uint8_t*>(counters.get()) + 32 + 4 * counters->length;
  for (std::uint32_t i = 0; i < counters->counters_len && cursor + 14 <= end; ++i) {
    std::uint32_t counter = 0;
    std::uint16_t nameLength = 0;
    std::memcpy(&counter, cursor, sizeof(counter));
    std::memcpy(&nameLength, cursor + 12, sizeof(nameLength));
    if (cursor + 14 + nameLength > end) {
      break;
    }
    const std::string_view name(reinterpret_cast<const char*>(cursor + 14), nameLength);
    kLog.debug("sync system counter \"{}\" = 0x{:x}", name, counter);
    if (name == "IDLETIME") {
      m_idleCounter = counter;
    }
    cursor += (14U + nameLength + 3U) & ~3U;
  }
  if (m_idleCounter == 0) {
    kLog.info("X server has no IDLETIME counter: idle detection unavailable");
    return false;
  }
  m_syncEventBase = extension->first_event;
  m_syncState = 1;
  return true;
}

bool X11Connection::idleWatchesAvailable() { return initSync(); }

void X11Connection::armIdleAlarm(IdleWatch& watch, std::int64_t value, bool waitForInput, bool create) {
  value = std::max<std::int64_t>(value, 0);
  const std::uint32_t test =
      waitForInput ? XCB_SYNC_TESTTYPE_NEGATIVE_COMPARISON : XCB_SYNC_TESTTYPE_POSITIVE_COMPARISON;
  const auto hi = static_cast<std::uint32_t>(static_cast<std::uint64_t>(value) >> 32U);
  const auto lo = static_cast<std::uint32_t>(static_cast<std::uint64_t>(value) & 0xFFFFFFFFU);
  if (create) {
    // Values in XCB_SYNC_CA_* bit order; INT64s as (hi, lo).
    const std::array<std::uint32_t, 8> values = {
        m_idleCounter, XCB_SYNC_VALUETYPE_ABSOLUTE, hi, lo, test, 0, 0, 1,
    };
    xcb_sync_create_alarm(
        m_xcb, watch.alarm,
        XCB_SYNC_CA_COUNTER
            | XCB_SYNC_CA_VALUE_TYPE
            | XCB_SYNC_CA_VALUE
            | XCB_SYNC_CA_TEST_TYPE
            | XCB_SYNC_CA_DELTA
            | XCB_SYNC_CA_EVENTS,
        values.data()
    );
  } else {
    const std::array<std::uint32_t, 3> values = {hi, lo, test};
    xcb_sync_change_alarm(m_xcb, watch.alarm, XCB_SYNC_CA_VALUE | XCB_SYNC_CA_TEST_TYPE, values.data());
  }
  flush();
}

std::optional<std::int64_t> X11Connection::currentIdleMs() {
  XcbReply<xcb_sync_query_counter_reply_t> reply(
      xcb_sync_query_counter_reply(m_xcb, xcb_sync_query_counter(m_xcb, m_idleCounter), nullptr)
  );
  if (!reply) {
    return std::nullopt;
  }
  return (static_cast<std::int64_t>(reply->counter_value.hi) << 32) | reply->counter_value.lo;
}

std::uint64_t X11Connection::addIdleWatch(std::chrono::milliseconds timeout, IdleCallback callback) {
  if (!initSync()) {
    return 0;
  }
  auto watch = std::make_unique<IdleWatch>();
  watch->id = m_nextIdleWatchId++;
  watch->alarm = xcb_generate_id(m_xcb);
  watch->timeoutMs = std::max<std::int64_t>(timeout.count(), 1);
  watch->callback = std::move(callback);
  IdleWatch& ref = *watch;
  m_idleWatches.push_back(std::move(watch));

  const std::int64_t idleNow = currentIdleMs().value_or(0);
  if (idleNow >= ref.timeoutMs) {
    // Already idle past the timeout: wait for input (alarm) or a full timeout from now (timer).
    ref.fresh = true;
    armIdleAlarm(ref, idleNow - 1, /*waitForInput=*/true, /*create=*/true);
    ref.freshTimer.start(std::chrono::milliseconds(ref.timeoutMs), [this, id = ref.id] {
      const auto it = std::ranges::find(m_idleWatches, id, [](const auto& w) { return w->id; });
      if (it == m_idleWatches.end() || !(*it)->fresh) {
        return;
      }
      IdleWatch& w = **it;
      w.fresh = false;
      w.idle = true; // the alarm is still waiting for input, which is now the resume signal
      const IdleCallback cb = w.callback;
      if (cb) {
        cb(true);
      }
    });
  } else {
    armIdleAlarm(ref, ref.timeoutMs, /*waitForInput=*/false, /*create=*/true);
  }
  return ref.id;
}

void X11Connection::removeIdleWatch(std::uint64_t id) {
  const auto it = std::ranges::find(m_idleWatches, id, [](const auto& w) { return w->id; });
  if (it == m_idleWatches.end()) {
    return;
  }
  if (m_xcb != nullptr) {
    xcb_sync_destroy_alarm(m_xcb, (*it)->alarm);
    flush();
  }
  m_idleWatches.erase(it);
}

void X11Connection::handleSyncAlarm(const xcb_generic_event_t* event) {
  const auto* ev = reinterpret_cast<const xcb_sync_alarm_notify_event_t*>(event);
  if (ev->state == XCB_SYNC_ALARMSTATE_DESTROYED) {
    return;
  }
  const auto it = std::ranges::find(m_idleWatches, ev->alarm, [](const auto& w) { return w->alarm; });
  if (it == m_idleWatches.end()) {
    return;
  }
  IdleWatch& watch = **it;
  if (watch.fresh) {
    // Input before the first timeout: from now on plain IDLETIME >= timeout. Nothing was reported yet.
    watch.fresh = false;
    watch.freshTimer.stop();
    armIdleAlarm(watch, watch.timeoutMs, /*waitForInput=*/false, /*create=*/false);
    return;
  }
  // The alarm's test holds: flip the state, re-arm for the opposite transition, then report.
  watch.idle = !watch.idle;
  if (watch.idle) {
    armIdleAlarm(watch, watch.timeoutMs - 1, /*waitForInput=*/true, /*create=*/false);
  } else {
    armIdleAlarm(watch, watch.timeoutMs, /*waitForInput=*/false, /*create=*/false);
  }
  const bool idle = watch.idle;
  const IdleCallback callback = watch.callback; // the callback may remove the watch
  if (callback) {
    callback(idle);
  }
}

std::vector<std::uint32_t> X11Connection::crtcsOfMonitor(std::uint32_t monitorId) {
  std::vector<std::uint32_t> crtcs;
  const X11Monitor* monitor = findMonitor(monitorId);
  if (monitor == nullptr || m_xcb == nullptr || !m_ext.randr) {
    return crtcs;
  }
  for (const std::uint32_t output : monitor->outputs) {
    XcbReply<xcb_randr_get_output_info_reply_t> info(
        xcb_randr_get_output_info_reply(m_xcb, xcb_randr_get_output_info(m_xcb, output, XCB_CURRENT_TIME), nullptr)
    );
    if (info && info->crtc != XCB_NONE && !std::ranges::contains(crtcs, info->crtc)) {
      crtcs.push_back(info->crtc);
    }
  }
  return crtcs;
}

std::uint32_t X11Connection::monitorGammaSize(std::uint32_t monitorId) {
  for (const std::uint32_t crtc : crtcsOfMonitor(monitorId)) {
    XcbReply<xcb_randr_get_crtc_gamma_size_reply_t> size(
        xcb_randr_get_crtc_gamma_size_reply(m_xcb, xcb_randr_get_crtc_gamma_size(m_xcb, crtc), nullptr)
    );
    if (size && size->size > 1) {
      return size->size;
    }
  }
  return 0;
}

bool X11Connection::setMonitorGamma(std::uint32_t monitorId, const std::vector<std::uint16_t>& planarRamp) {
  const std::size_t inSize = planarRamp.size() / 3;
  if (inSize < 2) {
    return false;
  }
  bool applied = false;
  for (const std::uint32_t crtc : crtcsOfMonitor(monitorId)) {
    XcbReply<xcb_randr_get_crtc_gamma_reply_t> current(
        xcb_randr_get_crtc_gamma_reply(m_xcb, xcb_randr_get_crtc_gamma(m_xcb, crtc), nullptr)
    );
    if (!current || current->size < 2) {
      continue;
    }
    const std::size_t size = current->size;
    if (!m_savedGamma.contains(crtc)) {
      std::vector<std::uint16_t> saved(3 * size);
      std::copy_n(xcb_randr_get_crtc_gamma_red(current.get()), size, saved.begin());
      std::copy_n(
          xcb_randr_get_crtc_gamma_green(current.get()), size, saved.begin() + static_cast<std::ptrdiff_t>(size)
      );
      std::copy_n(
          xcb_randr_get_crtc_gamma_blue(current.get()), size, saved.begin() + static_cast<std::ptrdiff_t>(2 * size)
      );
      m_savedGamma.emplace(crtc, std::move(saved));
    }
    std::vector<std::uint16_t> out(3 * size);
    for (std::size_t channel = 0; channel < 3; ++channel) {
      for (std::size_t i = 0; i < size; ++i) {
        const std::size_t src = size == inSize ? i : (i * (inSize - 1) + (size - 1) / 2) / (size - 1);
        out[channel * size + i] = planarRamp[channel * inSize + std::min(src, inSize - 1)];
      }
    }
    xcb_randr_set_crtc_gamma(
        m_xcb, crtc, static_cast<std::uint16_t>(size), out.data(), out.data() + size, out.data() + 2 * size
    );
    applied = true;
  }
  flush();
  return applied;
}

void X11Connection::restoreMonitorGamma(std::uint32_t monitorId) {
  for (const std::uint32_t crtc : crtcsOfMonitor(monitorId)) {
    const auto it = m_savedGamma.find(crtc);
    if (it == m_savedGamma.end()) {
      continue;
    }
    const std::size_t size = it->second.size() / 3;
    const std::uint16_t* ramp = it->second.data();
    xcb_randr_set_crtc_gamma(m_xcb, crtc, static_cast<std::uint16_t>(size), ramp, ramp + size, ramp + 2 * size);
    m_savedGamma.erase(it);
  }
  flush();
}

bool X11Connection::setDisplayPower(bool on) {
  if (m_xcb == nullptr) {
    return false;
  }
  const xcb_query_extension_reply_t* extension = xcb_get_extension_data(m_xcb, &xcb_dpms_id);
  if (extension == nullptr || extension->present == 0) {
    kLog.warn("DPMS extension missing: can't change display power");
    return false;
  }
  if (!on) {
    XcbReply<xcb_dpms_info_reply_t> info(xcb_dpms_info_reply(m_xcb, xcb_dpms_info(m_xcb), nullptr));
    if (info && info->state == 0) {
      xcb_dpms_enable(m_xcb);
      m_dpmsEnabledByUs = true;
    }
    xcb_dpms_force_level(m_xcb, XCB_DPMS_DPMS_MODE_OFF);
  } else {
    xcb_dpms_force_level(m_xcb, XCB_DPMS_DPMS_MODE_ON);
    if (m_dpmsEnabledByUs) {
      xcb_dpms_disable(m_xcb);
      m_dpmsEnabledByUs = false;
    }
  }
  flush();
  return true;
}

bool X11Connection::sendKeyChord(const std::vector<std::uint32_t>& linuxKeys) {
  if (m_xcb == nullptr || linuxKeys.empty()) {
    return false;
  }
  const xcb_query_extension_reply_t* extension = xcb_get_extension_data(m_xcb, &xcb_test_id);
  if (extension == nullptr || extension->present == 0) {
    kLog.warn("XTEST extension missing: can't send key presses");
    return false;
  }
  constexpr std::uint32_t kEvdevOffset = 8;
  for (const std::uint32_t key : linuxKeys) {
    xcb_test_fake_input(
        m_xcb, XCB_KEY_PRESS, static_cast<std::uint8_t>(key + kEvdevOffset), XCB_CURRENT_TIME, XCB_WINDOW_NONE, 0, 0, 0
    );
  }
  for (auto it = linuxKeys.rbegin(); it != linuxKeys.rend(); ++it) {
    xcb_test_fake_input(
        m_xcb, XCB_KEY_RELEASE, static_cast<std::uint8_t>(*it + kEvdevOffset), XCB_CURRENT_TIME, XCB_WINDOW_NONE, 0, 0,
        0
    );
  }
  flush();
  return true;
}

X11Connection::LockKeys X11Connection::lockKeys() const {
  if (m_xkbState == nullptr) {
    return {};
  }
  auto led = [this](const char* name) { return xkb_state_led_name_is_active(m_xkbState, name) > 0; };
  return {.capsLock = led(XKB_LED_NAME_CAPS), .numLock = led(XKB_LED_NAME_NUM), .scrollLock = led(XKB_LED_NAME_SCROLL)};
}

std::vector<std::string> X11Connection::keyboardLayoutNames() const {
  std::vector<std::string> names;
  if (m_xkbKeymap == nullptr) {
    return names;
  }
  const xkb_layout_index_t count = xkb_keymap_num_layouts(m_xkbKeymap);
  for (xkb_layout_index_t i = 0; i < count; ++i) {
    const char* name = xkb_keymap_layout_get_name(m_xkbKeymap, i);
    names.emplace_back(name != nullptr ? name : "");
  }
  return names;
}

int X11Connection::currentKeyboardLayoutIndex() const {
  if (m_xkbState == nullptr) {
    return -1;
  }
  return static_cast<int>(xkb_state_serialize_layout(m_xkbState, XKB_STATE_LAYOUT_EFFECTIVE));
}

bool X11Connection::cycleKeyboardLayout() {
  if (!m_ext.xkb || m_xkbKeymap == nullptr) {
    return false;
  }
  const auto count = static_cast<int>(xkb_keymap_num_layouts(m_xkbKeymap));
  if (count < 2) {
    return false;
  }
  const int next = (std::max(0, currentKeyboardLayoutIndex()) + 1) % count;
  // The server applies it and reports XkbStateNotify, which updates m_xkbState and the shell's layout widgets.
  xcb_xkb_latch_lock_state(
      m_xcb, XCB_XKB_ID_USE_CORE_KBD, 0, 0, 1, static_cast<std::uint8_t>(next), 0, 0, 0
  );
  flush();
  return true;
}

std::string X11Connection::currentKeyboardLayoutName() const {
  if (m_xkbKeymap == nullptr || m_xkbState == nullptr) {
    return {};
  }
  const xkb_layout_index_t layout = xkb_state_serialize_layout(m_xkbState, XKB_STATE_LAYOUT_EFFECTIVE);
  const char* name = xkb_keymap_layout_get_name(m_xkbKeymap, layout);
  return name != nullptr ? name : "";
}

void X11Connection::initCompositorWatch() {
  m_compositorSelection = atom(std::format("_NET_WM_CM_S{}", m_screenNumber));
  if (m_ext.xfixes) {
    xcb_xfixes_select_selection_input(
        m_xcb, root(), m_compositorSelection,
        XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER
            | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY
            | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE
    );
  }
  updateCompositorOwner();
}

void X11Connection::updateCompositorOwner() {
  XcbReply<xcb_get_selection_owner_reply_t> reply(
      xcb_get_selection_owner_reply(m_xcb, xcb_get_selection_owner(m_xcb, m_compositorSelection), nullptr)
  );
  const bool running = reply != nullptr && reply->owner != XCB_WINDOW_NONE;
  if (running == m_compositorRunning) {
    return;
  }
  m_compositorRunning = running;
  kLog.info("compositing manager {}", running ? "running" : "not running (translucency unavailable)");
  if (m_compositorChangeCallback) {
    m_compositorChangeCallback();
  }
}

std::string X11Connection::windowManagerName() {
  const auto check = getCardinalProperty(root(), atom("_NET_SUPPORTING_WM_CHECK"), XCB_ATOM_WINDOW);
  if (check.empty() || check.front() == XCB_WINDOW_NONE) {
    return {};
  }
  return getStringProperty(check.front(), atom("_NET_WM_NAME")).value_or("");
}

void X11Connection::refreshMonitors() {
  std::vector<X11Monitor> monitors;
  if (m_ext.randr) {
    XcbReply<xcb_randr_get_monitors_reply_t> reply(
        xcb_randr_get_monitors_reply(m_xcb, xcb_randr_get_monitors(m_xcb, root(), 1), nullptr)
    );
    XcbReply<xcb_randr_get_screen_resources_current_reply_t> resources(xcb_randr_get_screen_resources_current_reply(
        m_xcb, xcb_randr_get_screen_resources_current(m_xcb, root()), nullptr
    ));
    if (reply != nullptr) {
      for (auto it = xcb_randr_get_monitors_monitors_iterator(reply.get()); it.rem > 0;
           xcb_randr_monitor_info_next(&it)) {
        const xcb_randr_monitor_info_t* info = it.data;
        X11Monitor monitor{
            .id = info->name,
            .name = atomName(info->name),
            .x = info->x,
            .y = info->y,
            .width = info->width,
            .height = info->height,
            .widthMm = info->width_in_millimeters,
            .heightMm = info->height_in_millimeters,
            .primary = info->primary != 0,
        };
        const xcb_randr_output_t* outputs = xcb_randr_monitor_info_outputs(info);
        const int outputCount = xcb_randr_monitor_info_outputs_length(info);
        monitor.outputs.assign(outputs, outputs + outputCount);

        if (resources != nullptr && outputCount > 0) {
          XcbReply<xcb_randr_get_output_info_reply_t> output(xcb_randr_get_output_info_reply(
              m_xcb, xcb_randr_get_output_info(m_xcb, outputs[0], resources->config_timestamp), nullptr
          ));
          if (output != nullptr && output->crtc != XCB_NONE) {
            XcbReply<xcb_randr_get_crtc_info_reply_t> crtc(xcb_randr_get_crtc_info_reply(
                m_xcb, xcb_randr_get_crtc_info(m_xcb, output->crtc, resources->config_timestamp), nullptr
            ));
            if (crtc != nullptr) {
              const xcb_randr_mode_info_t* modes = xcb_randr_get_screen_resources_current_modes(resources.get());
              const int modeCount = xcb_randr_get_screen_resources_current_modes_length(resources.get());
              for (int i = 0; i < modeCount; ++i) {
                if (modes[i].id != crtc->mode || modes[i].htotal == 0 || modes[i].vtotal == 0) {
                  continue;
                }
                double vtotal = modes[i].vtotal;
                if ((modes[i].mode_flags & XCB_RANDR_MODE_FLAG_DOUBLE_SCAN) != 0) {
                  vtotal *= 2.0;
                }
                if ((modes[i].mode_flags & XCB_RANDR_MODE_FLAG_INTERLACE) != 0) {
                  vtotal /= 2.0;
                }
                monitor.refreshHz = static_cast<double>(modes[i].dot_clock) / (modes[i].htotal * vtotal);
                break;
              }
            }
          }
        }
        monitors.push_back(std::move(monitor));
      }
    }
  }
  if (monitors.empty()) {
    monitors.push_back(
        X11Monitor{
            .id = 0,
            .name = "screen",
            .width = screenWidth(),
            .height = screenHeight(),
            .widthMm = m_screen->width_in_millimeters,
            .heightMm = m_screen->height_in_millimeters,
            .primary = true,
        }
    );
  }

  if (monitors == m_monitors) {
    return;
  }
  m_monitors = std::move(monitors);
  for (const auto& m : m_monitors) {
    kLog.info(
        "monitor {} {}x{}+{}+{} {:.2F}Hz{}", m.name, m.width, m.height, m.x, m.y, m.refreshHz,
        m.primary ? " primary" : ""
    );
  }
  if (m_monitorsChangedCallback) {
    m_monitorsChangedCallback();
  }
}

void X11Connection::scheduleMonitorRefresh() {
  // RandR sends bursts (screen, crtc and output notifies for one change); refresh once per burst.
  if (m_monitorRefreshQueued) {
    return;
  }
  m_monitorRefreshQueued = true;
  DeferredCall::callLater([this, alive = std::weak_ptr<int>(m_alive)] {
    if (alive.expired()) {
      return;
    }
    m_monitorRefreshQueued = false;
    if (m_xcb != nullptr) {
      refreshMonitors();
    }
  });
}

const X11Monitor* X11Connection::findMonitor(std::uint32_t id) const noexcept {
  const auto it = std::ranges::find(m_monitors, id, &X11Monitor::id);
  return it != m_monitors.end() ? &*it : nullptr;
}

const X11Monitor* X11Connection::primaryMonitor() const noexcept {
  const auto it = std::ranges::find(m_monitors, true, &X11Monitor::primary);
  if (it != m_monitors.end()) {
    return &*it;
  }
  return m_monitors.empty() ? nullptr : &m_monitors.front();
}

const X11Monitor* X11Connection::monitorAt(std::int32_t x, std::int32_t y) const noexcept {
  for (const auto& m : m_monitors) {
    if (x >= m.x
        && y >= m.y
        && x < m.x + static_cast<std::int32_t>(m.width)
        && y < m.y + static_cast<std::int32_t>(m.height)) {
      return &m;
    }
  }
  return nullptr;
}

void X11Connection::queryScrollValuators() {
  m_scrollValuators.clear();
  XcbReply<xcb_input_xi_query_device_reply_t> reply(
      xcb_input_xi_query_device_reply(m_xcb, xcb_input_xi_query_device(m_xcb, XCB_INPUT_DEVICE_ALL_MASTER), nullptr)
  );
  if (reply == nullptr) {
    return;
  }
  for (auto it = xcb_input_xi_query_device_infos_iterator(reply.get()); it.rem > 0;
       xcb_input_xi_device_info_next(&it)) {
    const xcb_input_xi_device_info_t* info = it.data;
    if (info->type != XCB_INPUT_DEVICE_TYPE_MASTER_POINTER) {
      continue;
    }
    for (auto classIt = xcb_input_xi_device_info_classes_iterator(info); classIt.rem > 0;
         xcb_input_device_class_next(&classIt)) {
      const xcb_input_device_class_t* cls = classIt.data;
      if (cls->type != XCB_INPUT_DEVICE_CLASS_TYPE_SCROLL) {
        continue;
      }
      const auto* scroll = reinterpret_cast<const xcb_input_scroll_class_t*>(cls);
      const double increment = fp3232(scroll->increment);
      m_scrollValuators.push_back(
          ScrollValuator{
              .number = scroll->number,
              .vertical = scroll->scroll_type == XCB_INPUT_SCROLL_TYPE_VERTICAL,
              .increment = increment != 0.0 ? increment : 1.0,
          }
      );
    }
    break; // first master pointer
  }
}

void X11Connection::registerWindow(xcb_window_t window, X11WindowEventSink* sink) { m_sinks[window] = sink; }

void X11Connection::unregisterWindow(xcb_window_t window) {
  m_sinks.erase(window);
  m_windowCursorShape.erase(window);
  if (m_reservations.erase(window) != 0) {
    scheduleReservationsChanged();
  }
}

void X11Connection::setReservation(
    xcb_window_t window, std::uint32_t monitorId, const std::array<std::int32_t, 4>& edges
) {
  const bool clear = edges == std::array<std::int32_t, 4>{};
  const auto it = m_reservations.find(window);
  if (it == m_reservations.end() ? clear : (it->second.monitorId == monitorId && it->second.edges == edges)) {
    return;
  }
  if (clear) {
    m_reservations.erase(it);
  } else {
    m_reservations[window] = Reservation{.monitorId = monitorId, .edges = edges};
  }
  scheduleReservationsChanged();
}

std::array<std::int32_t, 4> X11Connection::reservedEdges(std::uint32_t monitorId) const noexcept {
  std::array<std::int32_t, 4> total{};
  for (const auto& [window, reservation] : m_reservations) {
    if (reservation.monitorId == monitorId) {
      for (std::size_t i = 0; i < total.size(); ++i) {
        total[i] += reservation.edges[i]; // docks on one edge stack, as layer-shell exclusive zones do
      }
    }
  }
  return total;
}

void X11Connection::scheduleReservationsChanged() {
  if (m_reservationsChangeQueued) {
    return;
  }
  m_reservationsChangeQueued = true;
  DeferredCall::callLater([this, alive = std::weak_ptr<int>(m_alive)] {
    if (alive.expired()) {
      return;
    }
    m_reservationsChangeQueued = false;
    if (m_reservationsChangedCallback) {
      m_reservationsChangedCallback();
    }
  });
}

X11WindowEventSink* X11Connection::sinkFor(xcb_window_t window) const {
  const auto it = m_sinks.find(window);
  return it != m_sinks.end() ? it->second : nullptr;
}

void X11Connection::selectPointerInput(xcb_window_t window) {
  if (!m_ext.xinput2) {
    return; // core pointer events are part of the window's event mask
  }
  struct {
    xcb_input_event_mask_t head;
    std::uint32_t mask;
  } selection{
      .head = {.deviceid = XCB_INPUT_DEVICE_ALL_MASTER, .mask_len = 1},
      .mask = XCB_INPUT_XI_EVENT_MASK_MOTION
          | XCB_INPUT_XI_EVENT_MASK_BUTTON_PRESS
          | XCB_INPUT_XI_EVENT_MASK_BUTTON_RELEASE
          | XCB_INPUT_XI_EVENT_MASK_ENTER
          | XCB_INPUT_XI_EVENT_MASK_LEAVE,
  };
  xcb_input_xi_select_events(m_xcb, window, 1, &selection.head);
}

std::uint64_t X11Connection::addEventHook(EventHook hook) {
  const std::uint64_t token = m_nextListenerToken++;
  m_eventHooks.emplace_back(token, std::move(hook));
  return token;
}

void X11Connection::removeEventHook(std::uint64_t token) {
  std::erase_if(m_eventHooks, [token](const auto& entry) { return entry.first == token; });
}

xcb_window_t X11Connection::createHelperWindow() {
  if (m_xcb == nullptr) {
    return XCB_WINDOW_NONE;
  }
  const xcb_window_t window = xcb_generate_id(m_xcb);
  const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
  xcb_create_window(
      m_xcb, XCB_COPY_FROM_PARENT, window, root(), -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
      XCB_CW_EVENT_MASK, &mask
  );
  flush();
  return window;
}

void X11Connection::destroyHelperWindow(xcb_window_t window) {
  if (m_xcb != nullptr && window != XCB_WINDOW_NONE) {
    xcb_destroy_window(m_xcb, window);
    flush();
  }
}

std::size_t X11Connection::maxPropertyBytes() const {
  if (m_xcb == nullptr) {
    return 0;
  }
  // Maximum request length is in 4-byte units; leave room for the ChangeProperty header.
  const std::size_t bytes = static_cast<std::size_t>(xcb_get_maximum_request_length(m_xcb)) * 4;
  return std::min<std::size_t>(bytes > 64 ? bytes - 64 : bytes, 256 * 1024);
}

void X11Connection::watchForeignWindow(xcb_window_t window) {
  // Our own managed windows (settings) are in _NET_CLIENT_LIST too. The event mask is per client, so selecting here
  // would replace the window's own mask and cut it off from keys, focus and expose events.
  if (m_xcb == nullptr || window == XCB_WINDOW_NONE || sinkFor(window) != nullptr) {
    return;
  }
  const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
  xcb_change_window_attributes(m_xcb, window, XCB_CW_EVENT_MASK, &mask);
}

void X11Connection::unwatchForeignWindow(xcb_window_t window) {
  if (m_xcb == nullptr || window == XCB_WINDOW_NONE || sinkFor(window) != nullptr) {
    return;
  }
  const std::uint32_t mask = XCB_EVENT_MASK_NO_EVENT;
  xcb_change_window_attributes(m_xcb, window, XCB_CW_EVENT_MASK, &mask); // BadWindow if gone: logged, harmless
}

std::uint64_t X11Connection::addRootPropertyListener(PropertyCallback callback) {
  const std::uint64_t token = m_nextListenerToken++;
  m_rootPropertyListeners.emplace_back(token, std::move(callback));
  return token;
}

void X11Connection::removeRootPropertyListener(std::uint64_t token) {
  std::erase_if(m_rootPropertyListeners, [token](const auto& entry) { return entry.first == token; });
}

void X11Connection::selectRootXInputEvents() {
  if (!m_ext.xinput2 || m_xcb == nullptr) {
    return;
  }
  std::uint32_t mask = XCB_INPUT_XI_EVENT_MASK_DEVICE_CHANGED;
  if (!m_globalButtonListeners.empty()) {
    mask |= XCB_INPUT_XI_EVENT_MASK_RAW_BUTTON_PRESS;
  }
  struct {
    xcb_input_event_mask_t head;
    std::uint32_t mask;
  } selection{
      .head = {.deviceid = XCB_INPUT_DEVICE_ALL_MASTER, .mask_len = 1},
      .mask = mask,
  };
  xcb_input_xi_select_events(m_xcb, root(), 1, &selection.head);
  flush();
}

std::uint64_t X11Connection::addGlobalButtonListener(GlobalButtonCallback callback) {
  const std::uint64_t token = m_nextListenerToken++;
  const bool first = m_globalButtonListeners.empty();
  m_globalButtonListeners.emplace_back(token, std::move(callback));
  if (first) {
    selectRootXInputEvents();
  }
  return token;
}

void X11Connection::removeGlobalButtonListener(std::uint64_t token) {
  const std::size_t removed =
      std::erase_if(m_globalButtonListeners, [token](const auto& entry) { return entry.first == token; });
  if (removed > 0 && m_globalButtonListeners.empty()) {
    selectRootXInputEvents();
  }
}

void X11Connection::setCursor(xcb_window_t window, std::uint32_t shape) {
  if (m_cursorContext == nullptr || window == XCB_WINDOW_NONE) {
    return;
  }
  if (const auto it = m_windowCursorShape.find(window); it != m_windowCursorShape.end() && it->second == shape) {
    return;
  }
  auto cursorIt = m_cursors.find(shape);
  if (cursorIt == m_cursors.end()) {
    xcb_cursor_t cursor = XCB_CURSOR_NONE;
    for (const char* name : cursorNames(shape)) {
      cursor = xcb_cursor_load_cursor(m_cursorContext, name);
      if (cursor != XCB_CURSOR_NONE) {
        break;
      }
    }
    cursorIt = m_cursors.emplace(shape, cursor).first;
  }
  const std::uint32_t value = cursorIt->second;
  xcb_change_window_attributes(m_xcb, window, XCB_CW_CURSOR, &value);
  m_windowCursorShape[window] = shape;
}

void X11Connection::hideCursor(xcb_window_t window) {
  if (m_xcb == nullptr || window == XCB_WINDOW_NONE) {
    return;
  }
  constexpr std::uint32_t kHiddenShape = 0xFFFFFFFFU; // not a cursor-shape value; caches the blank cursor
  auto it = m_cursors.find(kHiddenShape);
  if (it == m_cursors.end()) {
    // A 1x1 cursor whose mask is empty: nothing is drawn.
    const xcb_pixmap_t pixmap = xcb_generate_id(m_xcb);
    xcb_create_pixmap(m_xcb, 1, pixmap, root(), 1, 1);
    const xcb_gcontext_t gc = xcb_generate_id(m_xcb);
    const std::uint32_t foreground = 0;
    xcb_create_gc(m_xcb, gc, pixmap, XCB_GC_FOREGROUND, &foreground);
    const xcb_rectangle_t rect{.x = 0, .y = 0, .width = 1, .height = 1};
    xcb_poly_fill_rectangle(m_xcb, pixmap, gc, 1, &rect);
    const xcb_cursor_t cursor = xcb_generate_id(m_xcb);
    xcb_create_cursor(m_xcb, cursor, pixmap, pixmap, 0, 0, 0, 0, 0, 0, 0, 0);
    xcb_free_gc(m_xcb, gc);
    xcb_free_pixmap(m_xcb, pixmap);
    it = m_cursors.emplace(kHiddenShape, cursor).first;
  }
  const std::uint32_t value = it->second;
  xcb_change_window_attributes(m_xcb, window, XCB_CW_CURSOR, &value);
  m_windowCursorShape[window] = kHiddenShape;
  flush();
}

std::optional<std::string> X11Connection::getStringProperty(xcb_window_t window, xcb_atom_t property) {
  if (m_xcb == nullptr || window == XCB_WINDOW_NONE || property == XCB_ATOM_NONE) {
    return std::nullopt;
  }
  XcbReply<xcb_get_property_reply_t> reply(xcb_get_property_reply(
      m_xcb, xcb_get_property(m_xcb, 0, window, property, XCB_GET_PROPERTY_TYPE_ANY, 0, 1U << 20), nullptr
  ));
  if (reply == nullptr || reply->type == XCB_ATOM_NONE || reply->format != 8) {
    return std::nullopt;
  }
  const auto* data = static_cast<const char*>(xcb_get_property_value(reply.get()));
  std::string value(data, static_cast<std::size_t>(xcb_get_property_value_length(reply.get())));
  while (!value.empty() && value.back() == '\0') {
    value.pop_back();
  }
  return value;
}

std::vector<std::string> X11Connection::getStringListProperty(xcb_window_t window, xcb_atom_t property) {
  std::vector<std::string> out;
  const auto raw = getStringProperty(window, property);
  if (!raw.has_value()) {
    return out;
  }
  std::size_t start = 0;
  while (start <= raw->size()) {
    const auto end = raw->find('\0', start);
    out.emplace_back(raw->substr(start, end == std::string::npos ? std::string::npos : end - start));
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return out;
}

std::vector<std::uint32_t>
X11Connection::getCardinalProperty(xcb_window_t window, xcb_atom_t property, xcb_atom_t type) {
  std::vector<std::uint32_t> out;
  if (m_xcb == nullptr || window == XCB_WINDOW_NONE || property == XCB_ATOM_NONE) {
    return out;
  }
  XcbReply<xcb_get_property_reply_t> reply(
      xcb_get_property_reply(m_xcb, xcb_get_property(m_xcb, 0, window, property, type, 0, 1U << 16), nullptr)
  );
  if (reply == nullptr || reply->format != 32) {
    return out;
  }
  const auto* data = static_cast<const std::uint32_t*>(xcb_get_property_value(reply.get()));
  out.assign(data, data + xcb_get_property_value_length(reply.get()) / 4);
  return out;
}

void X11Connection::sendRootMessage(xcb_window_t window, xcb_atom_t type, const std::array<std::uint32_t, 5>& data) {
  if (m_xcb == nullptr) {
    return;
  }
  xcb_client_message_event_t event{};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.format = 32;
  event.window = window;
  event.type = type;
  for (std::size_t i = 0; i < data.size(); ++i) {
    event.data.data32[i] = data[i];
  }
  xcb_send_event(
      m_xcb, 0, root(), XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
      reinterpret_cast<const char*>(&event)
  );
  flush();
}

bool X11Connection::windowManagerSupports(std::string_view atomName) {
  const auto supported = getCardinalProperty(root(), atom("_NET_SUPPORTED"), XCB_ATOM_ATOM);
  return std::ranges::contains(supported, atom(atomName));
}

void X11Connection::sync() {
  if (m_xcb == nullptr) {
    return;
  }
  std::free(xcb_get_input_focus_reply(m_xcb, xcb_get_input_focus(m_xcb), nullptr));
}

void X11Connection::flush() {
  if (m_xcb != nullptr) {
    xcb_flush(m_xcb);
  }
}

int X11Connection::pollTimeoutMs() const {
  if (m_xcb == nullptr) {
    return -1;
  }
  // Replies waited for outside dispatch can leave events in XCB's queue, where poll() can't see them.
  while (auto* event = xcb_poll_for_queued_event(m_xcb)) {
    m_queued.push_back(event);
  }
  return m_queued.empty() ? -1 : 0;
}

void X11Connection::doAddPollFds(std::vector<pollfd>& fds) {
  if (m_xcb == nullptr) {
    return;
  }
  xcb_flush(m_xcb);
  fds.push_back({.fd = xcb_get_file_descriptor(m_xcb), .events = POLLIN, .revents = 0});
}

void X11Connection::dispatch(const std::vector<pollfd>& /*fds*/, std::size_t /*startIdx*/) { dispatchEvents(); }

void X11Connection::dispatchEvents() {
  if (m_xcb == nullptr) {
    return;
  }
  while (!m_queued.empty()) {
    xcb_generic_event_t* event = m_queued.front();
    m_queued.pop_front();
    handleEvent(event);
    std::free(event);
  }
  while (auto* event = xcb_poll_for_event(m_xcb)) {
    handleEvent(event);
    std::free(event);
  }
  if (const int err = xcb_connection_has_error(m_xcb); err != 0) {
    static bool logged = false;
    if (!logged) {
      kLog.error("X connection lost (xcb error {})", err);
      logged = true;
    }
  }
  xcb_flush(m_xcb);
}

void X11Connection::handleEvent(xcb_generic_event_t* event) {
  const std::uint8_t type = event->response_type & 0x7F;

  if (!m_eventHooks.empty() && type != 0) {
    const auto hooks = m_eventHooks; // a hook may add or remove hooks
    for (const auto& [token, hook] : hooks) {
      if (hook(event)) {
        return;
      }
    }
  }

  if (type == 0) {
    const auto* error = reinterpret_cast<const xcb_generic_error_t*>(event);
    kLog.debug(
        "X error {} (request {}.{}, resource 0x{:x})", static_cast<int>(error->error_code),
        static_cast<int>(error->major_code), static_cast<int>(error->minor_code), error->resource_id
    );
    return;
  }

  if (m_ext.randr
      && (type == m_ext.randrEventBase + XCB_RANDR_SCREEN_CHANGE_NOTIFY
          || type == m_ext.randrEventBase + XCB_RANDR_NOTIFY)) {
    scheduleMonitorRefresh();
    return;
  }
  if (m_ext.xfixes && type == m_ext.xfixesEventBase + XCB_XFIXES_SELECTION_NOTIFY) {
    updateCompositorOwner();
    return;
  }
  if (m_ext.xkb && type == m_ext.xkbEventBase) {
    handleXkbEvent(event);
    return;
  }
  if (m_syncState > 0 && type == m_syncEventBase + XCB_SYNC_ALARM_NOTIFY) {
    handleSyncAlarm(event);
    return;
  }

  switch (type) {
  case XCB_GE_GENERIC:
    handleXInputEvent(reinterpret_cast<xcb_ge_generic_event_t*>(event));
    break;
  case XCB_EXPOSE: {
    const auto* ev = reinterpret_cast<const xcb_expose_event_t*>(event);
    if (ev->count == 0) {
      if (auto* sink = sinkFor(ev->window)) {
        sink->onX11Expose();
      }
    }
    break;
  }
  case XCB_CONFIGURE_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_configure_notify_event_t*>(event);
    if (ev->window == root()) {
      scheduleMonitorRefresh();
    } else if (auto* sink = sinkFor(ev->window)) {
      sink->onX11Configure(ev->x, ev->y, ev->width, ev->height);
    } else if (ev->event == ev->window && m_foreignWindowCallback) {
      m_foreignWindowCallback(ev->window, ForeignWindowEvent::Configure, XCB_ATOM_NONE);
    }
    break;
  }
  case XCB_MAP_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_map_notify_event_t*>(event);
    if (auto* sink = sinkFor(ev->window)) {
      sink->onX11MapState(true);
    }
    break;
  }
  case XCB_UNMAP_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_unmap_notify_event_t*>(event);
    if (auto* sink = sinkFor(ev->window)) {
      sink->onX11MapState(false);
    }
    break;
  }
  case XCB_DESTROY_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_destroy_notify_event_t*>(event);
    if (auto* sink = sinkFor(ev->window)) {
      sink->onX11Destroyed();
    } else if (ev->event == ev->window && m_foreignWindowCallback) {
      m_foreignWindowCallback(ev->window, ForeignWindowEvent::Destroyed, XCB_ATOM_NONE);
    }
    break;
  }
  case XCB_CLIENT_MESSAGE: {
    const auto* ev = reinterpret_cast<const xcb_client_message_event_t*>(event);
    if (ev->format == 32 && ev->type == atom("WM_PROTOCOLS") && ev->data.data32[0] == atom("WM_DELETE_WINDOW")) {
      if (auto* sink = sinkFor(ev->window)) {
        sink->onX11CloseRequest();
      }
    }
    break;
  }
  case XCB_KEY_PRESS:
  case XCB_KEY_RELEASE: {
    const auto* ev = reinterpret_cast<const xcb_key_press_event_t*>(event);
    handleKey(ev->event, ev->detail, type == XCB_KEY_PRESS, ev->time);
    break;
  }
  case XCB_FOCUS_IN:
  case XCB_FOCUS_OUT: {
    const auto* ev = reinterpret_cast<const xcb_focus_in_event_t*>(event);
    if (ev->detail == XCB_NOTIFY_DETAIL_POINTER) {
      break;
    }
    if (auto* sink = sinkFor(ev->event)) {
      if (type == XCB_FOCUS_OUT && m_composeState != nullptr) {
        xkb_compose_state_reset(m_composeState);
      }
      sink->onX11Focus(type == XCB_FOCUS_IN);
    }
    break;
  }
  case XCB_BUTTON_PRESS:
  case XCB_BUTTON_RELEASE: { // core fallback without XInput2
    const auto* ev = reinterpret_cast<const xcb_button_press_event_t*>(event);
    auto* sink = sinkFor(ev->event);
    if (sink == nullptr) {
      break;
    }
    const bool pressed = type == XCB_BUTTON_PRESS;
    if (ev->detail >= 4 && ev->detail <= 7) {
      if (pressed) {
        const bool vertical = ev->detail <= 5;
        const int dir = (ev->detail == 4 || ev->detail == 6) ? -1 : 1;
        sink->onX11Pointer(
            PointerEvent{
                .type = PointerEvent::Type::Axis,
                .sx = static_cast<double>(ev->event_x),
                .sy = static_cast<double>(ev->event_y),
                .time = ev->time,
                .axis = vertical ? kAxisVertical : kAxisHorizontal,
                .axisSource = kAxisSourceWheel,
                .axisValue = dir * kAxisUnitsPerStep,
                .axisDiscrete = dir,
                .axisValue120 = dir * 120,
                .axisLines = static_cast<float>(dir),
            }
        );
      }
      break;
    }
    if (const std::uint32_t button = linuxButton(ev->detail); button != 0) {
      sink->onX11Pointer(
          PointerEvent{
              .type = PointerEvent::Type::Button,
              .serial = ev->time,
              .sx = static_cast<double>(ev->event_x),
              .sy = static_cast<double>(ev->event_y),
              .time = ev->time,
              .button = button,
              .pressed = pressed,
          }
      );
    }
    break;
  }
  case XCB_MOTION_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_motion_notify_event_t*>(event);
    if (auto* sink = sinkFor(ev->event)) {
      sink->onX11Pointer(
          PointerEvent{
              .type = PointerEvent::Type::Motion,
              .serial = ev->time,
              .sx = static_cast<double>(ev->event_x),
              .sy = static_cast<double>(ev->event_y),
              .time = ev->time
          }
      );
    }
    break;
  }
  case XCB_ENTER_NOTIFY:
  case XCB_LEAVE_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_enter_notify_event_t*>(event);
    if (ev->detail == XCB_NOTIFY_DETAIL_INFERIOR) {
      break;
    }
    if (auto* sink = sinkFor(ev->event)) {
      sink->onX11Pointer(
          PointerEvent{
              .type = type == XCB_ENTER_NOTIFY ? PointerEvent::Type::Enter : PointerEvent::Type::Leave,
              .serial = ev->time,
              .sx = static_cast<double>(ev->event_x),
              .sy = static_cast<double>(ev->event_y),
              .time = ev->time,
          }
      );
    }
    break;
  }
  case XCB_PROPERTY_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_property_notify_event_t*>(event);
    if (ev->window != root()) {
      if (sinkFor(ev->window) == nullptr && m_foreignWindowCallback) {
        m_foreignWindowCallback(ev->window, ForeignWindowEvent::Property, ev->atom);
      }
      break;
    }
    if (ev->atom == atom("RESOURCE_MANAGER")) {
      initUiScale();
    }
    // Copy: a listener may add or remove listeners.
    const auto listeners = m_rootPropertyListeners;
    for (const auto& [token, callback] : listeners) {
      callback(ev->window, ev->atom);
    }
    break;
  }
  default:
    break;
  }
}

void X11Connection::handleXInputEvent(xcb_ge_generic_event_t* event) {
  if (!m_ext.xinput2 || event->extension != m_ext.xinputOpcode) {
    return;
  }

  switch (event->event_type) {
  case XCB_INPUT_DEVICE_CHANGED:
    queryScrollValuators();
    return;
  case XCB_INPUT_RAW_BUTTON_PRESS: {
    const auto* ev = reinterpret_cast<const xcb_input_raw_button_press_event_t*>(event);
    // Raw events carry physical button numbers; 4-7 are wheel steps on every common mapping.
    if (m_globalButtonListeners.empty() || (ev->detail >= 4 && ev->detail <= 7)) {
      return;
    }
    // Raw events have no position; one round trip, only while someone listens and only on clicks.
    XcbReply<xcb_query_pointer_reply_t> pointer(
        xcb_query_pointer_reply(m_xcb, xcb_query_pointer(m_xcb, root()), nullptr)
    );
    if (!pointer) {
      return;
    }
    const auto listeners = m_globalButtonListeners; // callbacks may remove themselves
    for (const auto& [token, callback] : listeners) {
      callback(pointer->root_x, pointer->root_y);
    }
    return;
  }
  case XCB_INPUT_ENTER:
  case XCB_INPUT_LEAVE: {
    const auto* ev = reinterpret_cast<const xcb_input_enter_event_t*>(event);
    if (ev->detail == XCB_INPUT_NOTIFY_DETAIL_INFERIOR) {
      return;
    }
    // Valuators keep moving while the pointer is elsewhere; restart the scroll baseline.
    for (auto& valuator : m_scrollValuators) {
      valuator.last.reset();
    }
    if (auto* sink = sinkFor(ev->event)) {
      sink->onX11Pointer(
          PointerEvent{
              .type = event->event_type == XCB_INPUT_ENTER ? PointerEvent::Type::Enter : PointerEvent::Type::Leave,
              .serial = ev->time,
              .sx = fp1616(ev->event_x),
              .sy = fp1616(ev->event_y),
              .time = ev->time,
          }
      );
    }
    return;
  }
  case XCB_INPUT_MOTION:
  case XCB_INPUT_BUTTON_PRESS:
  case XCB_INPUT_BUTTON_RELEASE:
    break;
  default:
    return;
  }

  // Motion and button events share one layout.
  auto* ev = reinterpret_cast<xcb_input_button_press_event_t*>(event);
  auto* sink = sinkFor(ev->event);
  if (sink == nullptr) {
    return;
  }
  const double x = fp1616(ev->event_x);
  const double y = fp1616(ev->event_y);

  if (event->event_type == XCB_INPUT_MOTION) {
    // Smooth scrolling arrives as scroll-class valuator changes on motion events.
    const std::uint32_t* mask = xcb_input_button_press_valuator_mask(ev);
    const xcb_input_fp3232_t* values = xcb_input_button_press_axisvalues(ev);
    const int maskWords = ev->valuators_len;
    int valueIndex = 0;
    double scroll[2] = {0.0, 0.0};
    bool scrolled[2] = {false, false};
    for (int bit = 0; bit < maskWords * 32; ++bit) {
      if ((mask[bit / 32] & (1U << (bit % 32))) == 0) {
        continue;
      }
      const double value = fp3232(values[valueIndex++]);
      for (auto& valuator : m_scrollValuators) {
        if (valuator.number != bit) {
          continue;
        }
        if (valuator.last.has_value()) {
          const int axis = valuator.vertical ? 0 : 1;
          scroll[axis] += (value - *valuator.last) / valuator.increment;
          scrolled[axis] = true;
        }
        valuator.last = value;
      }
    }
    bool anyScroll = false;
    for (int axis = 0; axis < 2; ++axis) {
      if (!scrolled[axis] || scroll[axis] == 0.0) {
        continue;
      }
      anyScroll = true;
      sink->onX11Pointer(
          PointerEvent{
              .type = PointerEvent::Type::Axis,
              .sx = x,
              .sy = y,
              .time = ev->time,
              .axis = axis == 0 ? kAxisVertical : kAxisHorizontal,
              .axisSource = kAxisSourceContinuous,
              .axisValue = scroll[axis] * kAxisUnitsPerStep,
              .axisValue120 = static_cast<std::int32_t>(std::lround(scroll[axis] * 120.0)),
              .axisLines = static_cast<float>(scroll[axis]),
          }
      );
    }
    if (!anyScroll) {
      sink->onX11Pointer(
          PointerEvent{.type = PointerEvent::Type::Motion, .serial = ev->time, .sx = x, .sy = y, .time = ev->time}
      );
    }
    return;
  }

  const bool pressed = event->event_type == XCB_INPUT_BUTTON_PRESS;
  const std::uint32_t xButton = ev->detail;
  if (xButton >= 4 && xButton <= 7) {
    // With smooth-scroll valuators the server also emulates wheel buttons; the valuators win.
    const bool emulated = (ev->flags & XCB_INPUT_POINTER_EVENT_FLAGS_POINTER_EMULATED) != 0;
    if (!pressed || (emulated && !m_scrollValuators.empty())) {
      return;
    }
    const bool vertical = xButton <= 5;
    const int dir = (xButton == 4 || xButton == 6) ? -1 : 1;
    sink->onX11Pointer(
        PointerEvent{
            .type = PointerEvent::Type::Axis,
            .sx = x,
            .sy = y,
            .time = ev->time,
            .axis = vertical ? kAxisVertical : kAxisHorizontal,
            .axisSource = kAxisSourceWheel,
            .axisValue = dir * kAxisUnitsPerStep,
            .axisDiscrete = dir,
            .axisValue120 = dir * 120,
            .axisLines = static_cast<float>(dir),
        }
    );
    return;
  }
  if (const std::uint32_t button = linuxButton(xButton); button != 0) {
    sink->onX11Pointer(
        PointerEvent{
            .type = PointerEvent::Type::Button,
            .serial = ev->time,
            .sx = x,
            .sy = y,
            .time = ev->time,
            .button = button,
            .pressed = pressed,
        }
    );
  }
}

void X11Connection::handleXkbEvent(xcb_generic_event_t* event) {
  struct XkbAny {
    std::uint8_t response_type;
    std::uint8_t xkbType;
    std::uint16_t sequence;
    xcb_timestamp_t time;
    std::uint8_t deviceID;
  };
  const auto* any = reinterpret_cast<const XkbAny*>(event);
  if (any->deviceID != m_coreKeyboardId) {
    return;
  }
  switch (any->xkbType) {
  case XCB_XKB_NEW_KEYBOARD_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_xkb_new_keyboard_notify_event_t*>(event);
    if ((ev->changed & XCB_XKB_NKN_DETAIL_KEYCODES) != 0) {
      reloadKeymap();
      if (m_keyboardStateCallback) {
        m_keyboardStateCallback(true, false);
      }
    }
    break;
  }
  case XCB_XKB_MAP_NOTIFY:
    reloadKeymap();
    if (m_keyboardStateCallback) {
      m_keyboardStateCallback(true, false);
    }
    break;
  case XCB_XKB_STATE_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_xkb_state_notify_event_t*>(event);
    if (m_xkbState != nullptr) {
      const xkb_layout_index_t layoutBefore = xkb_state_serialize_layout(m_xkbState, XKB_STATE_LAYOUT_EFFECTIVE);
      const std::uint32_t modifiersBefore = keyModifiers();
      xkb_state_update_mask(
          m_xkbState, ev->baseMods, ev->latchedMods, ev->lockedMods, static_cast<xkb_layout_index_t>(ev->baseGroup),
          static_cast<xkb_layout_index_t>(ev->latchedGroup), ev->lockedGroup
      );
      const bool layoutChanged = xkb_state_serialize_layout(m_xkbState, XKB_STATE_LAYOUT_EFFECTIVE) != layoutBefore;
      const bool modifiersChanged = keyModifiers() != modifiersBefore;
      if ((layoutChanged || modifiersChanged) && m_keyboardStateCallback) {
        m_keyboardStateCallback(layoutChanged, modifiersChanged);
      }
    }
    break;
  }
  default:
    break;
  }
}

void X11Connection::handleKey(xcb_window_t window, xcb_keycode_t keycode, bool pressed, std::uint32_t /*time*/) {
  auto* sink = sinkFor(window);
  if (sink == nullptr || m_xkbState == nullptr) {
    return;
  }
  const bool repeat = pressed && m_keysDown[keycode];
  m_keysDown[keycode] = pressed;

  auto sym = static_cast<std::uint32_t>(xkb_state_key_get_one_sym(m_xkbState, keycode));
  auto utf32 = static_cast<std::uint32_t>(xkb_state_key_get_utf32(m_xkbState, keycode));
  const std::uint32_t mods = keyModifiers();
  const std::uint32_t linuxKey = keycode >= 8 ? keycode - 8U : 0U;

  if (pressed && m_composeState != nullptr) {
    xkb_compose_state_feed(m_composeState, static_cast<xkb_keysym_t>(sym));
    switch (xkb_compose_state_get_status(m_composeState)) {
    case XKB_COMPOSE_COMPOSED:
      sym = static_cast<std::uint32_t>(xkb_compose_state_get_one_sym(m_composeState));
      utf32 = static_cast<std::uint32_t>(xkb_keysym_to_utf32(static_cast<xkb_keysym_t>(sym)));
      xkb_compose_state_reset(m_composeState);
      break;
    case XKB_COMPOSE_COMPOSING: {
      // Preview the dead key with its spacing counterpart, like WaylandSeat does.
      utf32 = static_cast<std::uint32_t>(xkb_keysym_to_utf32(static_cast<xkb_keysym_t>(sym)));
      if (utf32 == 0) {
        char symName[64];
        if (xkb_keysym_get_name(static_cast<xkb_keysym_t>(sym), symName, sizeof(symName)) > 0
            && std::strncmp(symName, "dead_", 5) == 0) {
          const xkb_keysym_t base = xkb_keysym_from_name(symName + 5, XKB_KEYSYM_NO_FLAGS);
          if (base != XKB_KEY_NoSymbol) {
            utf32 = static_cast<std::uint32_t>(xkb_keysym_to_utf32(base));
          }
        }
      }
      if (utf32 != 0) {
        sink->onX11Key(
            KeyboardEvent{
                .sym = sym, .utf32 = utf32, .key = linuxKey, .modifiers = mods, .pressed = true, .preedit = true
            }
        );
      }
      return;
    }
    case XKB_COMPOSE_CANCELLED:
      xkb_compose_state_reset(m_composeState);
      return;
    case XKB_COMPOSE_NOTHING:
      break;
    }
  }

  sink->onX11Key(
      KeyboardEvent{
          .sym = sym, .utf32 = utf32, .key = linuxKey, .modifiers = mods, .pressed = pressed, .repeat = repeat
      }
  );
}
