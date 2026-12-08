#include "shell/x11/x11_toplevels.h"

#include "core/log.h"
#include "shell/x11/x11_shell_backend.h"

#include <algorithm>
#include <format>
#include <unordered_set>
#include <vector>

namespace {

  constexpr Logger kLog("x11-toplevels");

  constexpr std::uint32_t kVxwmCommandActivate = 3;
  constexpr std::uint32_t kVxwmCommandClose = 6;
  constexpr std::uint32_t kEwmhSourcePager = 2;
  constexpr std::uint32_t kIconicState = 3;

} // namespace

X11Toplevels::X11Toplevels(X11ShellBackend& backend, WaylandToplevels& model) : m_backend(backend), m_model(model) {
  X11Connection& x11 = m_backend.connection();
  m_model.setForeignActions(this);
  x11.setForeignWindowCallback([this](xcb_window_t window, X11Connection::ForeignWindowEvent event, xcb_atom_t atom) {
    onForeignWindowEvent(window, static_cast<std::uint8_t>(event), atom);
  });
  m_rootListener = x11.addRootPropertyListener([this](xcb_window_t /*window*/, xcb_atom_t atom) {
    X11Connection& conn = m_backend.connection();
    if (atom == conn.atom("_NET_CLIENT_LIST")) {
      syncClientList();
    } else if (atom == conn.atom("_NET_ACTIVE_WINDOW")) {
      syncActiveWindow();
    }
  });
  syncClientList();
  syncActiveWindow();
  kLog.info("tracking {} window(s) from _NET_CLIENT_LIST", m_clients.size());
}

X11Toplevels::~X11Toplevels() {
  X11Connection& x11 = m_backend.connection();
  x11.removeRootPropertyListener(m_rootListener);
  x11.setForeignWindowCallback({});
  for (const auto& [window, client] : m_clients) {
    x11.unwatchForeignWindow(window);
    m_model.removeForeignToplevel(handleOf(*client));
  }
  m_clients.clear();
  m_model.setForeignActions(nullptr);
}

zwlr_foreign_toplevel_handle_v1* X11Toplevels::handleOf(const Client& client) {
  return reinterpret_cast<zwlr_foreign_toplevel_handle_v1*>(const_cast<Client*>(&client));
}

xcb_window_t X11Toplevels::windowFor(zwlr_foreign_toplevel_handle_v1* handle) const {
  const Client* client = clientFor(handle);
  return client != nullptr ? client->window : static_cast<xcb_window_t>(XCB_WINDOW_NONE);
}

X11Toplevels::Client* X11Toplevels::clientFor(zwlr_foreign_toplevel_handle_v1* handle) const {
  for (const auto& [window, client] : m_clients) {
    if (handleOf(*client) == handle) {
      return client.get();
    }
  }
  return nullptr;
}

void X11Toplevels::syncClientList() {
  X11Connection& x11 = m_backend.connection();
  const auto list = x11.getCardinalProperty(x11.root(), x11.atom("_NET_CLIENT_LIST"), XCB_ATOM_WINDOW);
  const std::unordered_set<xcb_window_t> present(list.begin(), list.end());

  std::vector<xcb_window_t> gone;
  for (const auto& [window, client] : m_clients) {
    if (!present.contains(window)) {
      gone.push_back(window);
    }
  }
  for (const xcb_window_t window : gone) {
    x11.unwatchForeignWindow(window);
    const auto node = m_clients.extract(window);
    m_model.removeForeignToplevel(handleOf(*node.mapped()));
  }

  for (const xcb_window_t window : list) {
    if (window == XCB_WINDOW_NONE || m_clients.contains(window)) {
      continue;
    }
    auto client = std::make_unique<Client>(Client{.window = window});
    Client& ref = *client;
    m_clients.emplace(window, std::move(client));
    x11.watchForeignWindow(window);
    m_model.addForeignToplevel(handleOf(ref));
    refreshTitle(ref);
    refreshAppId(ref);
    refreshState(ref);
    refreshOutput(ref);
    m_model.onHandleDone(handleOf(ref));
  }
}

void X11Toplevels::syncActiveWindow() {
  X11Connection& x11 = m_backend.connection();
  const auto active = x11.getCardinalProperty(x11.root(), x11.atom("_NET_ACTIVE_WINDOW"), XCB_ATOM_WINDOW);
  const xcb_window_t next = active.empty() ? static_cast<xcb_window_t>(XCB_WINDOW_NONE) : static_cast<xcb_window_t>(active.front());
  if (next == m_activeWindow) {
    return;
  }
  const xcb_window_t previous = m_activeWindow;
  m_activeWindow = next;
  for (const xcb_window_t window : {previous, next}) {
    if (const auto it = m_clients.find(window); it != m_clients.end()) {
      refreshState(*it->second);
      m_model.onHandleDone(handleOf(*it->second));
    }
  }
}

void X11Toplevels::refreshTitle(Client& client) {
  X11Connection& x11 = m_backend.connection();
  auto title = x11.getStringProperty(client.window, x11.atom("_NET_WM_NAME"));
  if (!title.has_value() || title->empty()) {
    title = x11.getStringProperty(client.window, XCB_ATOM_WM_NAME);
  }
  m_model.onHandleTitle(handleOf(client), title.value_or("").c_str());
}

void X11Toplevels::refreshAppId(Client& client) {
  X11Connection& x11 = m_backend.connection();
  const auto parts = x11.getStringListProperty(client.window, XCB_ATOM_WM_CLASS); // instance, class
  std::string appId;
  if (parts.size() >= 2 && !parts[1].empty()) {
    appId = parts[1];
  } else if (!parts.empty()) {
    appId = parts[0];
  }
  m_model.onHandleAppId(handleOf(client), appId.c_str());
}

void X11Toplevels::refreshState(Client& client) {
  X11Connection& x11 = m_backend.connection();
  const auto states = x11.getCardinalProperty(client.window, x11.atom("_NET_WM_STATE"), XCB_ATOM_ATOM);
  const bool minimized = std::ranges::contains(states, x11.atom("_NET_WM_STATE_HIDDEN"));
  const bool fullscreen = std::ranges::contains(states, x11.atom("_NET_WM_STATE_FULLSCREEN"));
  m_model.setForeignState(handleOf(client), client.window == m_activeWindow, minimized, fullscreen);
}

void X11Toplevels::refreshOutput(Client& client) {
  xcb_connection_t* conn = m_backend.connection().xcb();
  auto* geometry = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, client.window), nullptr);
  auto* translated = xcb_translate_coordinates_reply(
      conn, xcb_translate_coordinates(conn, client.window, m_backend.connection().root(), 0, 0), nullptr
  );
  if (geometry != nullptr && translated != nullptr) {
    const std::int32_t cx = translated->dst_x + geometry->width / 2;
    const std::int32_t cy = translated->dst_y + geometry->height / 2;
    if (const X11Monitor* monitor = m_backend.connection().monitorAt(cx, cy); monitor != nullptr) {
      wl_output* output = m_backend.outputFor(monitor->id);
      if (output != client.output) {
        if (client.output != nullptr) {
          m_model.onHandleOutputLeave(handleOf(client), client.output);
        }
        client.output = output;
        m_model.onHandleOutputEnter(handleOf(client), output);
      }
    }
  }
  std::free(geometry);
  std::free(translated);
}

void X11Toplevels::onForeignWindowEvent(xcb_window_t window, std::uint8_t event, xcb_atom_t atom) {
  const auto it = m_clients.find(window);
  if (it == m_clients.end()) {
    return;
  }
  Client& client = *it->second;
  X11Connection& x11 = m_backend.connection();
  switch (static_cast<X11Connection::ForeignWindowEvent>(event)) {
  case X11Connection::ForeignWindowEvent::Property:
    if (atom == x11.atom("_NET_WM_NAME") || atom == XCB_ATOM_WM_NAME) {
      refreshTitle(client);
    } else if (atom == XCB_ATOM_WM_CLASS) {
      refreshAppId(client);
    } else if (atom == x11.atom("_NET_WM_STATE")) {
      refreshState(client);
    } else {
      return;
    }
    break;
  case X11Connection::ForeignWindowEvent::Configure:
    refreshOutput(client);
    break;
  case X11Connection::ForeignWindowEvent::Destroyed:
    // _NET_CLIENT_LIST follows; nothing to read from a destroyed window.
    return;
  }
  m_model.onHandleDone(handleOf(client));
}

bool X11Toplevels::vxwmCommands() {
  X11Connection& x11 = m_backend.connection();
  for (const X11Monitor& monitor : x11.monitors()) {
    if (x11.getStringProperty(x11.root(), x11.atom(std::format("_VXWM_MON_{}_{}", monitor.x, monitor.y))).has_value()) {
      return true;
    }
  }
  return false;
}

void X11Toplevels::activate(zwlr_foreign_toplevel_handle_v1* handle) {
  const Client* client = clientFor(handle);
  if (client == nullptr) {
    return;
  }
  X11Connection& x11 = m_backend.connection();
  if (vxwmCommands()) {
    x11.sendRootMessage(x11.root(), x11.atom("_VXWM_CMD"), {kVxwmCommandActivate, client->window, 0, 0, 0});
    return;
  }
  x11.sendRootMessage(
      client->window, x11.atom("_NET_ACTIVE_WINDOW"), {kEwmhSourcePager, XCB_CURRENT_TIME, m_activeWindow, 0, 0}
  );
}

bool X11Toplevels::minimize(zwlr_foreign_toplevel_handle_v1* handle) {
  const Client* client = clientFor(handle);
  X11Connection& x11 = m_backend.connection();
  if (client == nullptr || !x11.windowManagerSupports("_NET_WM_STATE_HIDDEN")) {
    return false;
  }
  // ICCCM iconify request; EWMH WMs reflect it as _NET_WM_STATE_HIDDEN.
  x11.sendRootMessage(client->window, x11.atom("WM_CHANGE_STATE"), {kIconicState, 0, 0, 0, 0});
  return true;
}

void X11Toplevels::close(zwlr_foreign_toplevel_handle_v1* handle) {
  const Client* client = clientFor(handle);
  if (client == nullptr) {
    return;
  }
  X11Connection& x11 = m_backend.connection();
  if (vxwmCommands()) {
    x11.sendRootMessage(x11.root(), x11.atom("_VXWM_CMD"), {kVxwmCommandClose, client->window, 0, 0, 0});
    return;
  }
  if (x11.windowManagerSupports("_NET_CLOSE_WINDOW")) {
    x11.sendRootMessage(client->window, x11.atom("_NET_CLOSE_WINDOW"), {XCB_CURRENT_TIME, kEwmhSourcePager, 0, 0, 0});
    return;
  }
  // No WM support: ask the client directly (ICCCM WM_DELETE_WINDOW), when it takes part in that protocol.
  const auto protocols = x11.getCardinalProperty(client->window, x11.atom("WM_PROTOCOLS"), XCB_ATOM_ATOM);
  const xcb_atom_t deleteWindow = x11.atom("WM_DELETE_WINDOW");
  if (!std::ranges::contains(protocols, deleteWindow)) {
    kLog.warn("can't close window 0x{:x}: no _NET_CLOSE_WINDOW support and no WM_DELETE_WINDOW", client->window);
    return;
  }
  xcb_client_message_event_t event{};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.format = 32;
  event.window = client->window;
  event.type = x11.atom("WM_PROTOCOLS");
  event.data.data32[0] = deleteWindow;
  event.data.data32[1] = XCB_CURRENT_TIME;
  xcb_send_event(x11.xcb(), 0, client->window, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&event));
  x11.flush();
}
