#pragma once

#include <functional>
#include <memory>

class ShellLayerSurface;
struct wl_output;

// A session lock provided by a non-Wayland display backend (X11), used by LockScreen when there is no
// ext-session-lock-v1 manager. It mirrors that protocol: lock surfaces are created per output, `locked` arrives once
// the lock covers every output and owns the input, `finished` when the backend cannot (or can no longer) lock.
class ForeignSessionLock {
public:
  struct Events {
    std::function<void()> locked;
    std::function<void()> finished;
  };

  virtual ~ForeignSessionLock() = default;

  // The lock surface for one output, or nullptr.
  [[nodiscard]] virtual std::unique_ptr<ShellLayerSurface> createSurface(wl_output* output) = 0;

  // Ends the lock (the user authenticated, or the lock request is withdrawn). Destroying the lock without calling
  // this first means the shell is going away while locked: the backend then keeps the session locked if it can,
  // like a Wayland compositor does when the locker dies.
  virtual void unlock() = 0;
};

using ForeignSessionLockFactory = std::function<std::unique_ptr<ForeignSessionLock>(ForeignSessionLock::Events events)>;

// Installed by a foreign display backend for its lifetime; pass {} to remove it.
void setForeignSessionLockFactory(ForeignSessionLockFactory factory);
[[nodiscard]] bool foreignSessionLockAvailable();
// nullptr when no factory is installed or the backend cannot start a lock.
[[nodiscard]] std::unique_ptr<ForeignSessionLock> createForeignSessionLock(ForeignSessionLock::Events events);
