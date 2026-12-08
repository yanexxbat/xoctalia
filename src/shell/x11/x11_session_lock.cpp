#include "shell/x11/x11_session_lock.h"

#include "core/deferred_call.h"
#include "core/log.h"
#include "shell/x11/x11_layer_surface.h"
#include "shell/x11/x11_shell_backend.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

#ifndef NOCTALIA_X11_LOCK_GUARD
#define NOCTALIA_X11_LOCK_GUARD ""
#endif

namespace {

  constexpr Logger kLog("x11-lock");

  constexpr auto kAcquireInterval = std::chrono::milliseconds(16);
  constexpr auto kLockedInterval = std::chrono::milliseconds(1000);
  constexpr auto kAcquireTimeout = std::chrono::seconds(3);
  constexpr const char* kGuardName = "noctalia-x11-lock-guard";

  // Guard protocol, one byte each on the guard's stdin: 'L' the session is locked, 'U' unlocked (the guard exits).
  // End of file without 'U' (the shell exited or crashed) makes the guard lock the session itself.
  constexpr char kGuardLocked = 'L';
  constexpr char kGuardUnlocked = 'U';

  std::string resolveGuardPath() {
    if (const char* env = std::getenv("NOCTALIA_X11_LOCK_GUARD_PATH"); env != nullptr && *env == '/') {
      return ::access(env, X_OK) == 0 ? std::string(env) : std::string();
    }
    std::array<char, PATH_MAX> exe{};
    const ssize_t n = ::readlink("/proc/self/exe", exe.data(), exe.size() - 1);
    if (n > 0) {
      std::string path(exe.data(), static_cast<std::size_t>(n));
      if (const auto slash = path.rfind('/'); slash != std::string::npos) {
        path.resize(slash + 1);
        path += kGuardName;
        if (::access(path.c_str(), X_OK) == 0) {
          return path;
        }
      }
    }
    const std::string installed = NOCTALIA_X11_LOCK_GUARD;
    if (!installed.empty() && ::access(installed.c_str(), X_OK) == 0) {
      return installed;
    }
    return {};
  }

  // Starts `path` detached (double fork + setsid: not our child, not in our session or process group) with `fd` as its
  // stdin. Only async-signal-safe calls run between fork and exec.
  bool spawnDetached(const std::string& path, int fd) {
    const pid_t intermediate = ::fork();
    if (intermediate < 0) {
      return false;
    }
    if (intermediate == 0) {
      const pid_t guard = ::fork();
      if (guard != 0) {
        ::_exit(guard < 0 ? 1 : 0);
      }
      ::setsid();
      std::signal(SIGPIPE, SIG_DFL);
      if (::dup2(fd, STDIN_FILENO) < 0) {
        ::_exit(127);
      }
      for (int other = 3; other < 1024; ++other) {
        ::close(other);
      }
      char* const argv[] = {const_cast<char*>(path.c_str()), nullptr};
      ::execv(path.c_str(), argv);
      ::_exit(127);
    }
    int status = 0;
    while (::waitpid(intermediate, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
  }

} // namespace

X11SessionLock::X11SessionLock(X11ShellBackend& backend, Events events)
    : m_backend(backend), m_events(std::move(events)), m_startedAt(std::chrono::steady_clock::now()) {
  // From here on, no other shell window may take or drop a grab: a panel closing while the lock comes up would
  // otherwise release the lock's keyboard grab (grabs belong to the client, not the window).
  m_backend.connection().setInputGrabsReserved(true);
  m_eventHook = m_backend.connection().addEventHook([this](const xcb_generic_event_t* event) { return onEvent(event); });
  startGuard();
  m_timer.startRepeating(kAcquireInterval, [this] { tick(); });
}

X11SessionLock::~X11SessionLock() {
  m_timer.stop();
  if (m_eventHook != 0) {
    m_backend.connection().removeEventHook(m_eventHook);
  }
  setWatchRootStacking(false);
  if (!m_unlocked) {
    // The shell is going away while locked. Our windows and grabs end with this process; the guard sees its stdin
    // close and locks the session itself.
    kLog.warn("session lock dropped without unlock; the lock guard keeps the session locked");
  }
  if (m_guardFd >= 0) {
    ::close(m_guardFd);
    m_guardFd = -1;
  }
  releaseInput();
}

std::unique_ptr<ShellLayerSurface> X11SessionLock::createSurface(wl_output* output) {
  auto surface = std::make_unique<X11LayerSurface>(
      m_backend,
      LayerSurfaceConfig{
          .nameSpace = "noctalia-lock",
          .layer = LayerShellLayer::Overlay,
          .anchor = LayerShellAnchor::Top | LayerShellAnchor::Bottom | LayerShellAnchor::Left | LayerShellAnchor::Right,
          .width = 0,
          .height = 0,
          .exclusiveZone = -1,
          .keyboard = LayerShellKeyboard::None,
      }
  );
  surface->markAsLockSurface();
  (void)output; // X11LayerSurface::initialize(output) places it; the lock surface calls it
  queueRaise();
  return surface;
}

void X11SessionLock::unlock() {
  if (m_unlocked) {
    return;
  }
  m_unlocked = true;
  m_timer.stop();
  sendGuard(kGuardUnlocked);
  if (m_guardFd >= 0) {
    ::close(m_guardFd);
    m_guardFd = -1;
  }
  setWatchRootStacking(false);
  releaseInput();
  m_backend.restoreKeyboardGrab();
  kLog.info("session unlocked");
}

std::vector<X11LayerSurface*> X11SessionLock::lockSurfaces() const { return m_backend.lockSurfaces(); }

void X11SessionLock::tick() {
  if (m_unlocked || m_failed) {
    return;
  }
  const std::vector<X11LayerSurface*> surfaces = lockSurfaces();
  const bool allMapped = !surfaces.empty() && std::ranges::all_of(surfaces, [](X11LayerSurface* surface) {
    return surface->x11Surface().mapped();
  });

  if (allMapped) {
    raiseLockWindows();
    const bool grabWindowAlive = std::ranges::any_of(surfaces, [this](X11LayerSurface* surface) {
      return surface->x11Surface().window() == m_grabWindow;
    });
    if (!grabWindowAlive) {
      // First grab, or the grab window went away with its monitor (which ended the grab).
      m_grabWindow = XCB_WINDOW_NONE;
      for (X11LayerSurface* surface : surfaces) {
        if (grabInput(surface->x11Surface().window())) {
          m_grabWindow = surface->x11Surface().window();
          break;
        }
      }
    }
  }

  if (!m_locked) {
    if (m_grabWindow != XCB_WINDOW_NONE && allMapped) {
      m_locked = true;
      setWatchRootStacking(true);
      sendGuard(kGuardLocked);
      m_timer.startRepeating(kLockedInterval, [this] { tick(); });
      kLog.info("session locked ({} lock window{})", surfaces.size(), surfaces.size() == 1 ? "" : "s");
      if (m_events.locked) {
        m_events.locked();
      }
      return;
    }
    if (std::chrono::steady_clock::now() - m_startedAt > kAcquireTimeout) {
      fail(m_grabWindow == XCB_WINDOW_NONE && allMapped ? "another client holds the keyboard or pointer grab"
                                                         : "lock windows did not appear");
    }
    return;
  }

  if (m_grabWindow == XCB_WINDOW_NONE) {
    // Locked, but the grab could not be moved to a remaining lock window. Keep trying every tick; the windows still
    // cover the screen meanwhile.
    kLog.warn("lost the input grab; retrying");
  }
}

bool X11SessionLock::grabInput(xcb_window_t window) {
  xcb_connection_t* conn = m_backend.connection().xcb();
  if (conn == nullptr || window == XCB_WINDOW_NONE) {
    return false;
  }
  auto* keyboard = xcb_grab_keyboard_reply(
      conn, xcb_grab_keyboard(conn, 0, window, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC), nullptr
  );
  const bool keyboardOk = keyboard != nullptr && keyboard->status == XCB_GRAB_STATUS_SUCCESS;
  std::free(keyboard);
  if (!keyboardOk) {
    return false;
  }
  constexpr std::uint16_t kPointerMask = XCB_EVENT_MASK_BUTTON_PRESS
      | XCB_EVENT_MASK_BUTTON_RELEASE
      | XCB_EVENT_MASK_POINTER_MOTION
      | XCB_EVENT_MASK_ENTER_WINDOW
      | XCB_EVENT_MASK_LEAVE_WINDOW;
  auto* pointer = xcb_grab_pointer_reply(
      conn,
      xcb_grab_pointer(
          conn, 1, window, kPointerMask, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_WINDOW_NONE, XCB_CURSOR_NONE,
          XCB_CURRENT_TIME
      ),
      nullptr
  );
  const bool pointerOk = pointer != nullptr && pointer->status == XCB_GRAB_STATUS_SUCCESS;
  std::free(pointer);
  if (!pointerOk) {
    xcb_ungrab_keyboard(conn, XCB_CURRENT_TIME);
    m_backend.connection().flush();
    return false;
  }
  return true;
}

void X11SessionLock::releaseInput() {
  X11Connection& x11 = m_backend.connection();
  if (x11.xcb() != nullptr) {
    xcb_ungrab_keyboard(x11.xcb(), XCB_CURRENT_TIME);
    xcb_ungrab_pointer(x11.xcb(), XCB_CURRENT_TIME);
    x11.flush();
  }
  m_grabWindow = XCB_WINDOW_NONE;
  x11.setInputGrabsReserved(false);
}

void X11SessionLock::raiseLockWindows() {
  xcb_connection_t* conn = m_backend.connection().xcb();
  if (conn == nullptr) {
    return;
  }
  const std::uint32_t above = XCB_STACK_MODE_ABOVE;
  for (X11LayerSurface* surface : lockSurfaces()) {
    if (const xcb_window_t window = surface->x11Surface().window(); window != XCB_WINDOW_NONE) {
      xcb_configure_window(conn, window, XCB_CONFIG_WINDOW_STACK_MODE, &above);
    }
  }
  m_backend.connection().flush();
}

void X11SessionLock::queueRaise() {
  if (m_raiseQueued) {
    return;
  }
  m_raiseQueued = true;
  DeferredCall::callLater([this, alive = std::weak_ptr<int>(m_alive)] {
    if (alive.expired()) {
      return;
    }
    m_raiseQueued = false;
    if (!m_unlocked) {
      raiseLockWindows();
    }
  });
}

bool X11SessionLock::onEvent(const xcb_generic_event_t* event) {
  if (!m_watchingRoot) {
    return false;
  }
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
  const xcb_window_t root = m_backend.connection().root();
  if (notify->event != root || notify->window == root) {
    return false; // StructureNotify on a window itself: normal dispatch
  }
  // A child of the root mapped, moved or restacked. Restack the lock above it, unless it is a lock window.
  if (type == XCB_MAP_NOTIFY || type == XCB_CONFIGURE_NOTIFY || type == XCB_CIRCULATE_NOTIFY) {
    const auto surfaces = lockSurfaces();
    const bool ours = std::ranges::any_of(surfaces, [notify](X11LayerSurface* surface) {
      return surface->x11Surface().window() == notify->window;
    });
    if (!ours) {
      queueRaise();
    }
  }
  return true; // SubstructureNotify is selected only for this; keep the duplicates away from normal dispatch
}

void X11SessionLock::setWatchRootStacking(bool watch) {
  if (watch == m_watchingRoot) {
    return;
  }
  X11Connection& x11 = m_backend.connection();
  if (x11.xcb() == nullptr) {
    return;
  }
  m_watchingRoot = watch;
  // The connection selects PropertyChange and StructureNotify on the root (X11Connection::initExtensions).
  std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
  if (watch) {
    mask |= XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
  }
  xcb_change_window_attributes(x11.xcb(), x11.root(), XCB_CW_EVENT_MASK, &mask);
  x11.flush();
}

void X11SessionLock::fail(const char* reason) {
  if (m_failed) {
    return;
  }
  m_failed = true;
  m_timer.stop();
  kLog.warn("cannot lock the session: {}", reason);
  // LockScreen destroys this lock from `finished`; never do that inside our own timer callback.
  DeferredCall::callLater([this, alive = std::weak_ptr<int>(m_alive)] {
    if (!alive.expired() && m_events.finished) {
      m_events.finished();
    }
  });
}

void X11SessionLock::startGuard() {
  const std::string path = resolveGuardPath();
  if (path.empty()) {
    kLog.warn("{} not found: if the shell crashes while locked, the session unlocks", kGuardName);
    return;
  }
  std::array<int, 2> fds{-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data()) != 0) {
    kLog.warn("lock guard: socketpair failed: {}", std::strerror(errno));
    return;
  }
  // fds[1] becomes the guard's stdin (dup2 clears CLOEXEC on the copy); fds[0] stays here.
  if (!spawnDetached(path, fds[1])) {
    kLog.warn("lock guard: could not start {}", path);
    ::close(fds[0]);
    ::close(fds[1]);
    return;
  }
  ::close(fds[1]);
  m_guardFd = fds[0];
  kLog.debug("lock guard started ({})", path);
}

void X11SessionLock::sendGuard(char message) {
  if (m_guardFd < 0) {
    return;
  }
  if (::send(m_guardFd, &message, 1, MSG_NOSIGNAL) != 1) {
    kLog.warn("lock guard is gone: {}", std::strerror(errno));
    ::close(m_guardFd);
    m_guardFd = -1;
  }
}
