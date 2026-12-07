#pragma once

#include "shell/wayland/shell_globals.h"

#include <cstdint>
#include <memory>
#include <vector>

class X11Connection;

// ext-idle-notify semantics on X11, from XSync IDLETIME alarms (X11Connection::addIdleWatch): "idled" once input has
// been idle for the timeout, "resumed" on the next input after that. X11 has no idle inhibitor protocol, so the shell
// reports its own inhibitors (caffeine) through setInhibited(); applications that inhibit through
// org.freedesktop.ScreenSaver are handled by IdleManager, and XResetScreenSaver (video players) resets IDLETIME.
class X11IdleNotifier final : public ForeignIdleNotifier {
public:
  explicit X11IdleNotifier(X11Connection& x11);
  ~X11IdleNotifier() override;

  X11IdleNotifier(const X11IdleNotifier&) = delete;
  X11IdleNotifier& operator=(const X11IdleNotifier&) = delete;

  ext_idle_notification_v1* createNotification(std::uint32_t timeoutMs, bool respectInhibitors) override;
  void setListener(
      ext_idle_notification_v1* notification, const ext_idle_notification_v1_listener* listener, void* data
  ) override;
  void destroyNotification(ext_idle_notification_v1* notification) override;

  // While inhibited, notifications that respect inhibitors don't report idle. Lifting it re-arms their alarms.
  void setInhibited(bool inhibited);

private:
  struct Notification {
    std::uint64_t watch = 0;
    std::uint32_t timeoutMs = 0;
    bool respectInhibitors = true;
    bool reportedIdle = false;
    const ext_idle_notification_v1_listener* listener = nullptr;
    void* data = nullptr;
  };

  void startWatch(Notification& notification);
  void onIdleChange(Notification& notification, bool idle);
  [[nodiscard]] Notification* find(ext_idle_notification_v1* handle) const;
  [[nodiscard]] static ext_idle_notification_v1* handleOf(const Notification& notification);

  X11Connection& m_x11;
  // Notification objects double as identities (their addresses are the handles).
  std::vector<std::unique_ptr<Notification>> m_notifications;
  bool m_inhibited = false;
};
