#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <xcb/xcb.h>

class ClipboardService;
class X11Connection;

// The CLIPBOARD selection for ClipboardService, behind the same DataControlOps table the Wayland data-control
// protocols use: ClipboardService keeps its history, persistence and orphan adoption unchanged.
//
//  incoming  XFixes reports a new owner -> TARGETS are read and mapped to MIME types (UTF8_STRING ->
//            text/plain;charset=utf-8, STRING -> text/plain, atoms that are MIME types as such) -> the service picks
//            one and asks for it -> ConvertSelection, INCR for large data -> bytes written to the service's pipe.
//  outgoing  the service creates a source and selects it -> this helper window owns CLIPBOARD and answers
//            SelectionRequests (TARGETS, TIMESTAMP, the offered types; INCR above the server's request size)
//            with bytes the service writes into a pipe.
//
// Pipe ends are read and written on short-lived threads so a large image never blocks the main loop; results come
// back through DeferredCall. PRIMARY is not handled.
class X11Clipboard {
public:
  explicit X11Clipboard(X11Connection& x11);
  ~X11Clipboard();

  X11Clipboard(const X11Clipboard&) = delete;
  X11Clipboard& operator=(const X11Clipboard&) = delete;

  // Binds the service to this transport (idempotent).
  bool attach(ClipboardService& service);

  // DataControlOps entry points (see x11_clipboard.cpp).
  struct Offer {
    std::vector<std::pair<std::string, xcb_atom_t>> types; // MIME type -> target atom
  };
  struct Source {
    std::vector<std::string> mimeTypes;
  };
  void* createSource();
  void destroySource(void* source);
  void offerType(void* source, const char* mimeType);
  void setSelection(void* source);
  void destroyOffer(void* offer);
  void receive(void* offer, const char* mimeType, int fd);

private:
  struct IncomingTransfer {
    int fd = -1;
    bool incr = false;
    std::vector<std::uint8_t> data;
  };
  struct OutgoingIncr {
    xcb_window_t requestor = XCB_WINDOW_NONE;
    xcb_atom_t property = XCB_ATOM_NONE;
    xcb_atom_t type = XCB_ATOM_NONE;
    std::shared_ptr<std::vector<std::uint8_t>> data;
    std::size_t offset = 0;
  };

  bool onEvent(const xcb_generic_event_t* event);
  void onOwnerChange(xcb_window_t owner);
  void onTargets(xcb_atom_t property);
  void onIncomingData(xcb_atom_t property);
  void onIncomingIncrChunk();
  void finishIncoming();
  void onSelectionRequest(const xcb_selection_request_event_t& request);
  void answerRequest(
      const xcb_selection_request_event_t& request, xcb_atom_t property, xcb_atom_t type,
      std::shared_ptr<std::vector<std::uint8_t>> data
  );
  void refuseRequest(const xcb_selection_request_event_t& request);
  void notifyRequestor(const xcb_selection_request_event_t& request, xcb_atom_t property);
  void onRequestorPropertyDeleted(xcb_window_t window, xcb_atom_t property);
  [[nodiscard]] std::vector<xcb_atom_t> targetsForSource(const Source& source);
  [[nodiscard]] std::string mimeForTarget(const Source& source, xcb_atom_t target);
  [[nodiscard]] xcb_atom_t atom(const char* name);

  X11Connection& m_x11;
  ClipboardService* m_service = nullptr;
  xcb_window_t m_window = XCB_WINDOW_NONE;
  std::uint64_t m_hook = 0;
  std::vector<std::unique_ptr<Offer>> m_offers;
  std::vector<std::unique_ptr<Source>> m_sources;
  Source* m_owned = nullptr;
  xcb_window_t m_lastOwner = XCB_WINDOW_NONE;
  std::unique_ptr<IncomingTransfer> m_incoming;
  std::deque<OutgoingIncr> m_outgoingIncr;
  std::shared_ptr<int> m_alive = std::make_shared<int>(0);
};
