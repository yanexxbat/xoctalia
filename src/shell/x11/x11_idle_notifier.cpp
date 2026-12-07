#include "shell/x11/x11_idle_notifier.h"

#include "core/log.h"
#include "ext-idle-notify-v1-client-protocol.h"
#include "x11/x11_connection.h"

#include <algorithm>
#include <chrono>

namespace {

  constexpr Logger kLog("x11-idle");

} // namespace

X11IdleNotifier::X11IdleNotifier(X11Connection& x11) : m_x11(x11) {}

X11IdleNotifier::~X11IdleNotifier() {
  for (const auto& notification : m_notifications) {
    m_x11.removeIdleWatch(notification->watch);
  }
}

ext_idle_notification_v1* X11IdleNotifier::handleOf(const Notification& notification) {
  return reinterpret_cast<ext_idle_notification_v1*>(const_cast<Notification*>(&notification));
}

X11IdleNotifier::Notification* X11IdleNotifier::find(ext_idle_notification_v1* handle) const {
  const auto it = std::ranges::find_if(m_notifications, [handle](const auto& n) { return handleOf(*n) == handle; });
  return it != m_notifications.end() ? it->get() : nullptr;
}

ext_idle_notification_v1* X11IdleNotifier::createNotification(std::uint32_t timeoutMs, bool respectInhibitors) {
  if (!m_x11.idleWatchesAvailable()) {
    return nullptr;
  }
  auto notification = std::make_unique<Notification>(
      Notification{.timeoutMs = std::max<std::uint32_t>(timeoutMs, 1), .respectInhibitors = respectInhibitors}
  );
  Notification& ref = *notification;
  m_notifications.push_back(std::move(notification));
  startWatch(ref);
  kLog.debug("idle notification {}ms{}", ref.timeoutMs, respectInhibitors ? "" : " (input only)");
  return handleOf(ref);
}

void X11IdleNotifier::startWatch(Notification& notification) {
  notification.watch =
      m_x11.addIdleWatch(std::chrono::milliseconds(notification.timeoutMs), [this, &notification](bool idle) {
        onIdleChange(notification, idle);
      });
}

void X11IdleNotifier::setListener(
    ext_idle_notification_v1* handle, const ext_idle_notification_v1_listener* listener, void* data
) {
  if (Notification* notification = find(handle); notification != nullptr) {
    notification->listener = listener;
    notification->data = data;
  }
}

void X11IdleNotifier::destroyNotification(ext_idle_notification_v1* handle) {
  const auto it = std::ranges::find_if(m_notifications, [handle](const auto& n) { return handleOf(*n) == handle; });
  if (it == m_notifications.end()) {
    return;
  }
  m_x11.removeIdleWatch((*it)->watch);
  m_notifications.erase(it);
}

void X11IdleNotifier::onIdleChange(Notification& notification, bool idle) {
  if (notification.listener == nullptr) {
    return;
  }
  // The listener may destroy the notification: read what we need first and touch nothing afterwards.
  const ext_idle_notification_v1_listener* listener = notification.listener;
  void* data = notification.data;
  ext_idle_notification_v1* handle = handleOf(notification);
  if (idle) {
    if (notification.respectInhibitors && m_inhibited) {
      return;
    }
    notification.reportedIdle = true;
    if (listener->idled != nullptr) {
      listener->idled(data, handle);
    }
    return;
  }
  if (!notification.reportedIdle) {
    return;
  }
  notification.reportedIdle = false;
  if (listener->resumed != nullptr) {
    listener->resumed(data, handle);
  }
}

void X11IdleNotifier::setInhibited(bool inhibited) {
  if (inhibited == m_inhibited) {
    return;
  }
  m_inhibited = inhibited;
  if (inhibited) {
    return;
  }
  // New alarms measure from the last input, like the old ones: if the user has been idle longer than a timeout already
  // (caffeine switched off from a timer or IPC), that notification reports idle at once.
  for (const auto& notification : m_notifications) {
    if (notification->respectInhibitors && !notification->reportedIdle) {
      m_x11.removeIdleWatch(notification->watch);
      startWatch(*notification);
    }
  }
}
