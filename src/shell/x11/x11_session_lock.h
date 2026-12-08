#pragma once

#include "core/timer_manager.h"
#include "shell/lockscreen/foreign_session_lock.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>
#include <xcb/xcb.h>

class X11LayerSurface;
class X11ShellBackend;

// The session lock on X11. X11 cannot give the guarantees of ext-session-lock-v1, so this gets as close as an X client
// can, the way X lockers (i3lock, xsecurelock) do:
//  - one override-redirect window per monitor, raised again whenever another window maps or restacks;
//  - an active keyboard grab (owner_events off) and pointer grab on a lock window: no other client sees input, and
//    other clients' passive grabs (WM shortcuts) cannot fire. `locked` is sent only once both grabs are held and every
//    lock window is mapped; if another client holds a grab for 3 s, the lock fails (`finished`) instead of pretending;
//  - while locked, no other window of the shell may take or release a grab (X11Connection::setInputGrabsReserved);
//  - a separate guard process (noctalia-x11-lock-guard). If the shell exits or crashes without unlocking, the guard
//    covers every monitor, grabs the input and asks for the password itself (through noctalia-pam-helper).
// What X11 cannot prevent: switching to a text console (Ctrl+Alt+Fn) and killing the X server
// (Ctrl+Alt+Backspace) unless the X server is configured to disallow them (DontVTSwitch, DontZap).
class X11SessionLock final : public ForeignSessionLock {
public:
  X11SessionLock(X11ShellBackend& backend, Events events);
  ~X11SessionLock() override;

  X11SessionLock(const X11SessionLock&) = delete;
  X11SessionLock& operator=(const X11SessionLock&) = delete;

  [[nodiscard]] std::unique_ptr<ShellLayerSurface> createSurface(wl_output* output) override;
  void unlock() override;

private:
  [[nodiscard]] std::vector<X11LayerSurface*> lockSurfaces() const;
  void tick();
  bool grabInput(xcb_window_t window);
  void releaseInput();
  void raiseLockWindows();
  void queueRaise();
  bool onEvent(const xcb_generic_event_t* event);
  void setWatchRootStacking(bool watch);
  void fail(const char* reason);
  void startGuard();
  void sendGuard(char message);

  X11ShellBackend& m_backend;
  Events m_events;
  Timer m_timer;
  std::chrono::steady_clock::time_point m_startedAt;
  xcb_window_t m_grabWindow = XCB_WINDOW_NONE;
  std::uint64_t m_eventHook = 0;
  int m_guardFd = -1;
  bool m_locked = false;
  bool m_failed = false;
  bool m_unlocked = false;
  bool m_raiseQueued = false;
  bool m_watchingRoot = false;
  std::shared_ptr<int> m_alive = std::make_shared<int>(0);
};
