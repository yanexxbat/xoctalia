#include "shell/x11/x11_workspace_backend.h"

#include "core/log.h"
#include "shell/x11/x11_shell_backend.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <format>
#include <optional>

namespace {

  constexpr Logger kLog("x11-workspaces");

  std::string vxwmMonitorProperty(const X11Monitor& monitor) {
    return std::format("_VXWM_MON_{}_{}", monitor.x, monitor.y);
  }

} // namespace

X11WorkspaceBackend::X11WorkspaceBackend(X11ShellBackend& backend) : m_backend(backend) {
  refresh();
  m_available = m_vxwm || m_desktopCount > 0;
  m_listener = m_backend.connection().addRootPropertyListener([this](xcb_window_t /*window*/, xcb_atom_t atom) {
    if (isWatchedAtom(atom) && refresh() && m_changeCallback) {
      m_changeCallback();
    }
  });
  kLog.info("{}: {} desktop name(s), {} monitor(s) with tag state", backendName(), m_names.size(), m_tags.size());
}

X11WorkspaceBackend::~X11WorkspaceBackend() { cleanup(); }

void X11WorkspaceBackend::cleanup() {
  if (m_listener != 0) {
    m_backend.connection().removeRootPropertyListener(m_listener);
    m_listener = 0;
  }
}

bool X11WorkspaceBackend::isWatchedAtom(xcb_atom_t atom) {
  X11Connection& x11 = m_backend.connection();
  if (atom == x11.atom("_NET_CURRENT_DESKTOP")
      || atom == x11.atom("_NET_NUMBER_OF_DESKTOPS")
      || atom == x11.atom("_NET_DESKTOP_NAMES")) {
    return true;
  }
  for (const X11Monitor& monitor : x11.monitors()) {
    if (atom == x11.atom(vxwmMonitorProperty(monitor))) { // cached after the first intern
      return true;
    }
  }
  return false;
}

bool X11WorkspaceBackend::refresh() {
  X11Connection& x11 = m_backend.connection();
  const xcb_window_t root = x11.root();

  std::vector<std::string> names = x11.getStringListProperty(root, x11.atom("_NET_DESKTOP_NAMES"));
  const auto count = x11.getCardinalProperty(root, x11.atom("_NET_NUMBER_OF_DESKTOPS"));
  const auto current = x11.getCardinalProperty(root, x11.atom("_NET_CURRENT_DESKTOP"));
  const std::uint32_t desktopCount = count.empty() ? 0 : count.front();
  const std::uint32_t currentDesktop = current.empty() ? 0 : current.front();

  std::unordered_map<std::uint32_t, MonitorTags> tags;
  for (const X11Monitor& monitor : x11.monitors()) {
    const auto value = x11.getStringProperty(root, x11.atom(vxwmMonitorProperty(monitor)));
    if (!value.has_value()) {
      continue;
    }
    unsigned selected = 0;
    unsigned occupied = 0;
    unsigned urgent = 0;
    int floating = 0;
    int cx = 0;
    int cy = 0;
    int focused = 0;
    if (std::sscanf(
            value->c_str(), "%u %u %u %d %d %d %d", &selected, &occupied, &urgent, &floating, &cx, &cy, &focused
        )
        >= 3) {
      tags.emplace(
          monitor.id, MonitorTags{.selected = selected, .occupied = occupied, .urgent = urgent, .focused = focused != 0}
      );
    }
  }

  const bool vxwm = !tags.empty();
  // VXWM rewrites its properties on every bar redraw, mostly with unchanged values: report real changes only.
  const bool changed = vxwm != m_vxwm
      || names != m_names
      || desktopCount != m_desktopCount
      || (!vxwm && currentDesktop != m_currentDesktop)
      || tags != m_tags;
  m_vxwm = vxwm;
  m_names = std::move(names);
  m_desktopCount = desktopCount;
  m_currentDesktop = currentDesktop;
  m_tags = std::move(tags);
  return changed;
}

std::vector<Workspace> X11WorkspaceBackend::workspacesFor(std::uint32_t monitorId) const {
  std::vector<Workspace> result;
  if (m_vxwm) {
    const auto it = m_tags.find(monitorId);
    if (it == m_tags.end()) {
      return result;
    }
    const std::size_t count = !m_names.empty() ? std::min<std::size_t>(m_names.size(), 32) : 9;
    for (std::size_t i = 0; i < count; ++i) {
      const std::uint32_t bit = 1U << i;
      result.push_back(
          Workspace{
              .id = std::to_string(i + 1),
              .name = i < m_names.size() ? m_names[i] : std::to_string(i + 1),
              .coordinates = {static_cast<std::uint32_t>(i)},
              .index = static_cast<std::uint32_t>(i + 1),
              .active = (it->second.selected & bit) != 0,
              .urgent = (it->second.urgent & bit) != 0,
              .occupied = (it->second.occupied & bit) != 0,
          }
      );
    }
    return result;
  }
  for (std::uint32_t i = 0; i < m_desktopCount; ++i) {
    result.push_back(
        Workspace{
            .id = std::to_string(i + 1),
            .name = i < m_names.size() ? m_names[i] : std::to_string(i + 1),
            .coordinates = {i},
            .index = i + 1,
            .active = i == m_currentDesktop,
        }
    );
  }
  return result;
}

std::uint32_t X11WorkspaceBackend::focusedMonitor() const {
  for (const auto& [monitorId, tags] : m_tags) {
    if (tags.focused) {
      return monitorId;
    }
  }
  const X11Monitor* primary = m_backend.connection().primaryMonitor();
  return primary != nullptr ? primary->id : 0;
}

std::vector<Workspace> X11WorkspaceBackend::all() const { return workspacesFor(focusedMonitor()); }

std::vector<Workspace> X11WorkspaceBackend::forOutput(wl_output* output) const {
  const std::optional<std::uint32_t> monitorId = m_backend.monitorFor(output);
  return workspacesFor(monitorId.value_or(focusedMonitor()));
}

std::optional<std::uint32_t> X11WorkspaceBackend::parseIndex(const std::string& id) {
  std::uint32_t value = 0;
  const auto [end, ec] = std::from_chars(id.data(), id.data() + id.size(), value);
  if (ec != std::errc{} || end != id.data() + id.size() || value == 0) {
    return std::nullopt;
  }
  return value - 1;
}

void X11WorkspaceBackend::activate(const std::string& id) {
  const std::uint32_t monitorId = focusedMonitor();
  activateForOutput(m_backend.outputFor(monitorId), id);
}

void X11WorkspaceBackend::activateForOutput(wl_output* output, const Workspace& workspace) {
  activateForOutput(output, std::to_string(workspace.index)); // index is 1-based, like the id
}

void X11WorkspaceBackend::activateForOutput(wl_output* output, const std::string& id) {
  const std::optional<std::uint32_t> index = parseIndex(id);
  if (!index.has_value()) {
    return;
  }
  X11Connection& x11 = m_backend.connection();
  if (!m_vxwm) {
    sendRootMessage(x11.atom("_NET_CURRENT_DESKTOP"), *index, XCB_CURRENT_TIME);
    return;
  }

  // VXWM's workspace command addresses ten workspaces: 0-4 on the first landscape monitor, 5-9 on the next one.
  constexpr std::uint32_t kTagsPerMonitor = 5;
  if (*index >= kTagsPerMonitor) {
    kLog.debug("tag {} can't be switched through _VXWM_CMD (only the first {} tags)", *index + 1, kTagsPerMonitor);
    return;
  }
  const std::optional<std::uint32_t> monitorId = m_backend.monitorFor(output);
  const X11Monitor* main = nullptr;
  for (const X11Monitor& monitor : x11.monitors()) {
    if (monitor.width >= monitor.height) {
      main = &monitor;
      break;
    }
  }
  const bool onMain = main == nullptr || !monitorId.has_value() || *monitorId == main->id;
  constexpr std::uint32_t kVxwmCommandWorkspace = 1;
  sendRootMessage(x11.atom("_VXWM_CMD"), kVxwmCommandWorkspace, onMain ? *index : kTagsPerMonitor + *index);
}

void X11WorkspaceBackend::sendRootMessage(xcb_atom_t type, std::uint32_t data0, std::uint32_t data1) {
  X11Connection& x11 = m_backend.connection();
  xcb_client_message_event_t event{};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.format = 32;
  event.window = x11.root();
  event.type = type;
  event.data.data32[0] = data0;
  event.data.data32[1] = data1;
  xcb_send_event(
      x11.xcb(), 0, x11.root(), XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
      reinterpret_cast<const char*>(&event)
  );
  x11.flush();
}
