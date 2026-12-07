#include "shell/x11/x11_clipboard.h"

#include "core/deferred_call.h"
#include "core/log.h"
#include "shell/wayland/clipboard_service.h"
#include "x11/x11_connection.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <thread>
#include <unistd.h>
#include <xcb/xfixes.h>

namespace {

  constexpr Logger kLog("x11-clipboard");
  constexpr std::string_view kUtf8Mime = "text/plain;charset=utf-8";
  constexpr std::string_view kTextMime = "text/plain";

  X11Clipboard* g_clipboard = nullptr; // the DataControlOps functions have no context argument for sources/offers

  // DataControlOps on X11: the "manager" and the "device" are the X11Clipboard itself. The service attaches the
  // Wayland listeners it would use; they are never called, events reach the service's handlers directly.
  const DataControlOps kX11Ops = {
      .managerInterfaceName = "x11-clipboard",
      .bindManager = nullptr,
      .destroyManager = [](void* /*manager*/) {},
      .getDataDevice = [](void* manager, wl_seat* /*seat*/) -> void* { return manager; },
      .destroyDevice = [](void* /*device*/) {},
      .addDeviceListener = [](void* /*device*/, const void* /*listener*/, void* /*data*/) { return 0; },
      .createDataSource = [](void* /*manager*/) -> void* { return g_clipboard->createSource(); },
      .destroySource = [](void* source) { g_clipboard->destroySource(source); },
      .addSourceListener = [](void* /*source*/, const void* /*listener*/, void* /*data*/) { return 0; },
      .sourceOffer = [](void* source, const char* mimeType) { g_clipboard->offerType(source, mimeType); },
      .deviceSetSelection = [](void* /*device*/, void* source) { g_clipboard->setSelection(source); },
      .destroyOffer = [](void* offer) { g_clipboard->destroyOffer(offer); },
      .addOfferListener = [](void* /*offer*/, const void* /*listener*/, void* /*data*/) { return 0; },
      .offerReceive = [](void* offer, const char* mimeType, int fd) { g_clipboard->receive(offer, mimeType, fd); },
  };

  // Blocking writes/reads on a pipe end, off the main thread.
  void writeAllAndClose(int fd, std::vector<std::uint8_t> data) {
    std::thread([fd, data = std::move(data)] {
      const int flags = fcntl(fd, F_GETFL);
      if (flags >= 0) {
        fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
      }
      std::size_t offset = 0;
      while (offset < data.size()) {
        const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          break;
        }
        offset += static_cast<std::size_t>(n);
      }
      ::close(fd);
    }).detach();
  }

} // namespace

X11Clipboard::X11Clipboard(X11Connection& x11) : m_x11(x11) {
  g_clipboard = this;
  m_window = m_x11.createHelperWindow();
  m_hook = m_x11.addEventHook([this](const xcb_generic_event_t* event) { return onEvent(event); });
  if (m_x11.extensions().xfixes) {
    xcb_xfixes_select_selection_input(
        m_x11.xcb(), m_window, atom("CLIPBOARD"),
        XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER
            | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY
            | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE
    );
    m_x11.flush();
  } else {
    kLog.warn("XFixes missing: clipboard changes are not seen");
  }
}

X11Clipboard::~X11Clipboard() {
  m_x11.removeEventHook(m_hook);
  if (m_incoming != nullptr && m_incoming->fd >= 0) {
    ::close(m_incoming->fd);
  }
  m_x11.destroyHelperWindow(m_window);
  if (g_clipboard == this) {
    g_clipboard = nullptr;
  }
}

xcb_atom_t X11Clipboard::atom(const char* name) { return m_x11.atom(name); }

bool X11Clipboard::attach(ClipboardService& service) {
  if (m_service == &service) {
    return true;
  }
  m_service = &service;
  // bind() wants a seat; the X11 ops ignore it.
  if (!service.bind(this, &kX11Ops, reinterpret_cast<wl_seat*>(this))) {
    m_service = nullptr;
    return false;
  }
  // Report the current owner so the service starts with the present clipboard.
  auto* reply =
      xcb_get_selection_owner_reply(m_x11.xcb(), xcb_get_selection_owner(m_x11.xcb(), atom("CLIPBOARD")), nullptr);
  if (reply != nullptr) {
    onOwnerChange(reply->owner);
    std::free(reply);
  }
  return true;
}

// ── Outgoing (we own CLIPBOARD) ─────────────────────────────────────────────

void* X11Clipboard::createSource() {
  m_sources.push_back(std::make_unique<Source>());
  return m_sources.back().get();
}

void X11Clipboard::destroySource(void* source) {
  if (m_owned == source) {
    m_owned = nullptr;
    xcb_set_selection_owner(m_x11.xcb(), XCB_WINDOW_NONE, atom("CLIPBOARD"), XCB_CURRENT_TIME);
    m_x11.flush();
  }
  std::erase_if(m_sources, [source](const auto& s) { return s.get() == source; });
}

void X11Clipboard::offerType(void* source, const char* mimeType) {
  for (const auto& s : m_sources) {
    if (s.get() == source && mimeType != nullptr) {
      s->mimeTypes.emplace_back(mimeType);
    }
  }
}

void X11Clipboard::setSelection(void* source) {
  Source* previous = m_owned;
  m_owned = nullptr;
  for (const auto& s : m_sources) {
    if (s.get() == source) {
      m_owned = s.get();
    }
  }
  if (m_owned == nullptr) {
    xcb_set_selection_owner(m_x11.xcb(), XCB_WINDOW_NONE, atom("CLIPBOARD"), XCB_CURRENT_TIME);
  } else {
    xcb_set_selection_owner(m_x11.xcb(), m_window, atom("CLIPBOARD"), XCB_CURRENT_TIME);
  }
  m_x11.flush();
  if (previous != nullptr && previous != m_owned && m_service != nullptr) {
    m_service->handleSourceCancelled(previous);
  }
}

std::vector<xcb_atom_t> X11Clipboard::targetsForSource(const Source& source) {
  std::vector<xcb_atom_t> targets = {atom("TARGETS"), atom("TIMESTAMP")};
  bool text = false;
  for (const std::string& mime : source.mimeTypes) {
    targets.push_back(m_x11.atom(mime));
    text = text || mime == kUtf8Mime || mime == kTextMime || mime == "UTF8_STRING" || mime == "STRING";
  }
  if (text) {
    for (const char* name : {"UTF8_STRING", "STRING", "TEXT"}) {
      if (!std::ranges::contains(targets, atom(name))) {
        targets.push_back(atom(name));
      }
    }
  }
  return targets;
}

std::string X11Clipboard::mimeForTarget(const Source& source, xcb_atom_t target) {
  const std::string name = m_x11.atomName(target);
  if (std::ranges::contains(source.mimeTypes, name)) {
    return name;
  }
  if (name == "UTF8_STRING" || name == "TEXT" || name == "STRING") {
    for (const std::string_view candidate : {kUtf8Mime, kTextMime, std::string_view("UTF8_STRING")}) {
      if (std::ranges::contains(source.mimeTypes, candidate)) {
        return std::string(candidate);
      }
    }
  }
  return {};
}

void X11Clipboard::onSelectionRequest(const xcb_selection_request_event_t& request) {
  // Obsolete clients send no property; ICCCM says to use the target as the property then.
  const xcb_atom_t property = request.property != XCB_ATOM_NONE ? request.property : request.target;
  if (m_owned == nullptr || request.selection != atom("CLIPBOARD")) {
    refuseRequest(request);
    return;
  }
  if (request.target == atom("TARGETS")) {
    const std::vector<xcb_atom_t> targets = targetsForSource(*m_owned);
    xcb_change_property(
        m_x11.xcb(), XCB_PROP_MODE_REPLACE, request.requestor, property, XCB_ATOM_ATOM, 32,
        static_cast<std::uint32_t>(targets.size()), targets.data()
    );
    notifyRequestor(request, property);
    return;
  }
  if (request.target == atom("TIMESTAMP")) {
    const std::uint32_t time = XCB_CURRENT_TIME;
    xcb_change_property(
        m_x11.xcb(), XCB_PROP_MODE_REPLACE, request.requestor, property, XCB_ATOM_INTEGER, 32, 1, &time
    );
    notifyRequestor(request, property);
    return;
  }
  const std::string mime = mimeForTarget(*m_owned, request.target);
  if (mime.empty() || m_service == nullptr) {
    refuseRequest(request);
    return;
  }
  int fds[2];
  if (::pipe2(fds, O_CLOEXEC) != 0) {
    refuseRequest(request);
    return;
  }
  // The service writes the payload into fds[1] from its poll loop; collect it on a thread, answer on the main thread.
  m_service->handleSourceSend(m_owned, mime.c_str(), fds[1]);
  const xcb_atom_t type = request.target == atom("TEXT") ? atom("UTF8_STRING") : request.target;
  std::thread([readFd = fds[0], request, property, type, alive = std::weak_ptr<int>(m_alive), this] {
    auto data = std::make_shared<std::vector<std::uint8_t>>();
    std::uint8_t buffer[65536];
    for (;;) {
      const ssize_t n = ::read(readFd, buffer, sizeof(buffer));
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        break;
      }
      data->insert(data->end(), buffer, buffer + n);
    }
    ::close(readFd);
    DeferredCall::callLater([alive, this, request, property, type, data] {
      if (!alive.expired()) {
        answerRequest(request, property, type, data);
      }
    });
  }).detach();
}

void X11Clipboard::answerRequest(
    const xcb_selection_request_event_t& request, xcb_atom_t property, xcb_atom_t type,
    std::shared_ptr<std::vector<std::uint8_t>> data
) {
  const std::size_t limit = m_x11.maxPropertyBytes();
  if (data->size() <= limit) {
    xcb_change_property(
        m_x11.xcb(), XCB_PROP_MODE_REPLACE, request.requestor, property, type, 8,
        static_cast<std::uint32_t>(data->size()), data->data()
    );
    notifyRequestor(request, property);
    return;
  }
  // INCR: announce the size, then send a chunk each time the requestor deletes the property.
  const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
  xcb_change_window_attributes(m_x11.xcb(), request.requestor, XCB_CW_EVENT_MASK, &mask);
  const auto size = static_cast<std::uint32_t>(std::min<std::size_t>(data->size(), 0xFFFFFFFFU));
  xcb_change_property(m_x11.xcb(), XCB_PROP_MODE_REPLACE, request.requestor, property, atom("INCR"), 32, 1, &size);
  m_outgoingIncr.push_back(
      OutgoingIncr{.requestor = request.requestor, .property = property, .type = type, .data = std::move(data)}
  );
  notifyRequestor(request, property);
}

void X11Clipboard::onRequestorPropertyDeleted(xcb_window_t window, xcb_atom_t property) {
  const auto it = std::ranges::find_if(m_outgoingIncr, [&](const OutgoingIncr& t) {
    return t.requestor == window && t.property == property;
  });
  if (it == m_outgoingIncr.end()) {
    return;
  }
  const std::size_t chunk = std::min(m_x11.maxPropertyBytes(), it->data->size() - it->offset);
  xcb_change_property(
      m_x11.xcb(), XCB_PROP_MODE_REPLACE, window, property, it->type, 8, static_cast<std::uint32_t>(chunk),
      it->data->data() + it->offset
  );
  m_x11.flush();
  if (chunk == 0) {
    m_outgoingIncr.erase(it); // the zero-length write ends the transfer
    return;
  }
  it->offset += chunk;
}

void X11Clipboard::refuseRequest(const xcb_selection_request_event_t& request) {
  notifyRequestor(request, XCB_ATOM_NONE);
}

void X11Clipboard::notifyRequestor(const xcb_selection_request_event_t& request, xcb_atom_t property) {
  xcb_selection_notify_event_t notify{};
  notify.response_type = XCB_SELECTION_NOTIFY;
  notify.time = request.time;
  notify.requestor = request.requestor;
  notify.selection = request.selection;
  notify.target = request.target;
  notify.property = property;
  xcb_send_event(m_x11.xcb(), 0, request.requestor, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&notify));
  m_x11.flush();
}

// ── Incoming (another client owns CLIPBOARD) ────────────────────────────────

void X11Clipboard::onOwnerChange(xcb_window_t owner) {
  m_lastOwner = owner;
  if (owner == m_window || m_service == nullptr) {
    return; // our own selection
  }
  if (owner == XCB_WINDOW_NONE) {
    m_service->handleSelection(nullptr); // owner went away; the service may adopt its backup
    return;
  }
  xcb_convert_selection(
      m_x11.xcb(), m_window, atom("CLIPBOARD"), atom("TARGETS"), atom("_NOCTALIA_TARGETS"), XCB_CURRENT_TIME
  );
  m_x11.flush();
}

void X11Clipboard::onTargets(xcb_atom_t property) {
  if (m_service == nullptr) {
    return;
  }
  const std::vector<std::uint32_t> atoms = property == XCB_ATOM_NONE
      ? std::vector<std::uint32_t>{}
      : m_x11.getCardinalProperty(m_window, property, XCB_ATOM_ATOM);
  auto offer = std::make_unique<Offer>();
  for (const std::uint32_t target : atoms) {
    const std::string name = m_x11.atomName(target);
    if (name == "UTF8_STRING") {
      offer->types.emplace_back(std::string(kUtf8Mime), target);
    } else if (name == "STRING") {
      offer->types.emplace_back(std::string(kTextMime), target);
    } else if (name.find('/') != std::string::npos) {
      offer->types.emplace_back(name, target);
    }
  }
  if (offer->types.empty()) {
    m_service->handleSelection(nullptr);
    return;
  }
  Offer* raw = offer.get();
  m_offers.push_back(std::move(offer));
  m_service->handleDataOffer(raw);
  for (const auto& [mime, target] : raw->types) {
    m_service->handleOfferMimeType(raw, mime.c_str());
  }
  m_service->handleSelection(raw);
}

void X11Clipboard::destroyOffer(void* offer) {
  std::erase_if(m_offers, [offer](const auto& o) { return o.get() == offer; });
}

void X11Clipboard::receive(void* offerHandle, const char* mimeType, int fd) {
  // Like a Wayland receive request, this only borrows `fd`: the service closes its copy right after the call (on
  // Wayland libwayland has dup'ed it into the message by then). Keep a duplicate; never close the caller's fd.
  const auto it = std::ranges::find_if(m_offers, [offerHandle](const auto& o) { return o.get() == offerHandle; });
  if (it == m_offers.end() || mimeType == nullptr || fd < 0) {
    return;
  }
  const auto type = std::ranges::find_if((*it)->types, [mimeType](const auto& t) { return t.first == mimeType; });
  if (type == (*it)->types.end()) {
    return;
  }
  const int ownFd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (ownFd < 0) {
    return;
  }
  if (m_incoming != nullptr && m_incoming->fd >= 0) {
    ::close(m_incoming->fd); // a newer request replaces the old one
  }
  m_incoming = std::make_unique<IncomingTransfer>(IncomingTransfer{.fd = ownFd});
  xcb_convert_selection(
      m_x11.xcb(), m_window, atom("CLIPBOARD"), type->second, atom("_NOCTALIA_CLIPBOARD"), XCB_CURRENT_TIME
  );
  m_x11.flush();
}

void X11Clipboard::onIncomingData(xcb_atom_t property) {
  if (m_incoming == nullptr) {
    return;
  }
  if (property == XCB_ATOM_NONE) {
    finishIncoming(); // refused: the service sees an empty read
    return;
  }
  auto* reply = xcb_get_property_reply(
      m_x11.xcb(), xcb_get_property(m_x11.xcb(), 1, m_window, property, XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1FFFFFFF),
      nullptr
  );
  if (reply == nullptr) {
    finishIncoming();
    return;
  }
  if (reply->type == atom("INCR")) {
    m_incoming->incr = true; // chunks follow as PropertyNotify(NewValue); deleting the property asked for the first
  } else {
    const auto* bytes = static_cast<const std::uint8_t*>(xcb_get_property_value(reply));
    const int length = xcb_get_property_value_length(reply);
    m_incoming->data.insert(m_incoming->data.end(), bytes, bytes + length);
    finishIncoming();
  }
  std::free(reply);
  m_x11.flush();
}

void X11Clipboard::onIncomingIncrChunk() {
  if (m_incoming == nullptr || !m_incoming->incr) {
    return;
  }
  auto* reply = xcb_get_property_reply(
      m_x11.xcb(),
      xcb_get_property(m_x11.xcb(), 1, m_window, atom("_NOCTALIA_CLIPBOARD"), XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1FFFFFFF),
      nullptr
  );
  if (reply == nullptr) {
    finishIncoming();
    return;
  }
  const int length = xcb_get_property_value_length(reply);
  if (length == 0) {
    std::free(reply);
    finishIncoming();
    return;
  }
  const auto* bytes = static_cast<const std::uint8_t*>(xcb_get_property_value(reply));
  m_incoming->data.insert(m_incoming->data.end(), bytes, bytes + length);
  std::free(reply);
  m_x11.flush();
}

void X11Clipboard::finishIncoming() {
  if (m_incoming == nullptr) {
    return;
  }
  std::unique_ptr<IncomingTransfer> transfer = std::move(m_incoming);
  writeAllAndClose(transfer->fd, std::move(transfer->data));
}

// ── Events ───────────────────────────────────────────────────────────────────

bool X11Clipboard::onEvent(const xcb_generic_event_t* event) {
  const std::uint8_t type = event->response_type & 0x7F;
  if (m_x11.extensions().xfixes && type == m_x11.extensions().xfixesEventBase + XCB_XFIXES_SELECTION_NOTIFY) {
    const auto* ev = reinterpret_cast<const xcb_xfixes_selection_notify_event_t*>(event);
    if (ev->selection != atom("CLIPBOARD")) {
      return false; // e.g. the compositor selection X11Connection watches
    }
    onOwnerChange(ev->owner);
    return true;
  }
  switch (type) {
  case XCB_SELECTION_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_selection_notify_event_t*>(event);
    if (ev->requestor != m_window) {
      return false;
    }
    if (ev->target == atom("TARGETS")) {
      onTargets(ev->property);
    } else {
      onIncomingData(ev->property);
    }
    return true;
  }
  case XCB_SELECTION_REQUEST: {
    const auto* ev = reinterpret_cast<const xcb_selection_request_event_t*>(event);
    if (ev->owner != m_window) {
      return false;
    }
    onSelectionRequest(*ev);
    return true;
  }
  case XCB_SELECTION_CLEAR: {
    const auto* ev = reinterpret_cast<const xcb_selection_clear_event_t*>(event);
    if (ev->owner != m_window || ev->selection != atom("CLIPBOARD")) {
      return false;
    }
    if (m_owned != nullptr && m_service != nullptr) {
      Source* lost = m_owned;
      m_owned = nullptr;
      m_service->handleSourceCancelled(lost);
    }
    return true;
  }
  case XCB_PROPERTY_NOTIFY: {
    const auto* ev = reinterpret_cast<const xcb_property_notify_event_t*>(event);
    if (ev->window == m_window) {
      if (ev->state == XCB_PROPERTY_NEW_VALUE && ev->atom == atom("_NOCTALIA_CLIPBOARD")) {
        onIncomingIncrChunk();
      }
      return true;
    }
    if (ev->state == XCB_PROPERTY_DELETE && !m_outgoingIncr.empty()) {
      onRequestorPropertyDeleted(ev->window, ev->atom);
    }
    return false; // the toplevel tracker may want it too
  }
  default:
    return false;
  }
}
