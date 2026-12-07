#pragma once

#include "wayland/wayland_extension.h"

#include <cstdint>
#include <functional>
#include <vector>

class WaylandConnection;
struct ext_idle_notification_v1;
struct ext_idle_notifier_v1;
struct ext_session_lock_manager_v1;
struct zwlr_gamma_control_manager_v1;
struct zwp_idle_inhibit_manager_v1;
struct ext_idle_notification_v1_listener;
struct wl_output;

// Idle notifications from a backend that is not a Wayland compositor (X11). The ext_idle_notification_v1* values it
// hands out are opaque identities; it calls the listener's idled/resumed functions like the protocol would.
class ForeignIdleNotifier {
public:
  virtual ~ForeignIdleNotifier() = default;
  // respectInhibitors: false for input-only notifications.
  virtual ext_idle_notification_v1* createNotification(std::uint32_t timeoutMs, bool respectInhibitors) = 0;
  virtual void setListener(
      ext_idle_notification_v1* notification, const ext_idle_notification_v1_listener* listener, void* data
  ) = 0;
  virtual void destroyNotification(ext_idle_notification_v1* notification) = 0;
};

// Gamma ramps from a backend that is not a Wayland compositor (X11 RandR). Ramps are planar: red, green, blue, each
// gammaSize() entries. restore() puts back the ramps from before the first setGamma().
class ForeignGammaControl {
public:
  virtual ~ForeignGammaControl() = default;
  [[nodiscard]] virtual std::uint32_t gammaSize(wl_output* output) = 0; // 0: not supported for this output
  virtual bool setGamma(wl_output* output, const std::vector<std::uint16_t>& planarRamp) = 0;
  virtual void restoreGamma(wl_output* output) = 0;
};

// Managers for shell services: session lock, idle notify and inhibit, and gamma control.
class ShellGlobals final : public WaylandExtension {
public:
  using ChangeCallback = std::function<void()>;

  explicit ShellGlobals(WaylandConnection& connection);

  void onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) override;
  void releaseGlobals() override;

  ext_session_lock_manager_v1* sessionLockManager() const noexcept { return m_sessionLockManager; }
  zwlr_gamma_control_manager_v1* gammaControlManager() const noexcept { return m_gammaControlManager; }
  bool hasGammaControl() const noexcept { return m_gammaControlManager != nullptr || m_foreignGamma != nullptr; }
  ForeignGammaControl* foreignGammaControl() const noexcept { return m_foreignGamma; }
  void setForeignGammaControl(ForeignGammaControl* control) noexcept { m_foreignGamma = control; }
  zwp_idle_inhibit_manager_v1* idleInhibitManager() const noexcept { return m_idleInhibitManager; }
  bool hasIdleNotifier() const noexcept { return m_idleNotifier != nullptr || m_foreignIdleNotifier != nullptr; }
  // A notifier plus what it needs to create notifications (a seat on Wayland).
  bool canCreateIdleNotifications() const noexcept;
  void setForeignIdleNotifier(ForeignIdleNotifier* notifier) noexcept { m_foreignIdleNotifier = notifier; }
  // Use these instead of ext_idle_notification_v1_add_listener / _destroy, so foreign notifications work too.
  void addIdleNotificationListener(
      ext_idle_notification_v1* notification, const ext_idle_notification_v1_listener* listener, void* data
  ) const;
  void destroyIdleNotification(ext_idle_notification_v1* notification) const;

  /// Fired when both `ext_idle_notifier_v1` and `wl_seat` are bound (including late registry globals).
  void setIdleCapabilitiesReadyCallback(ChangeCallback callback);
  /// Inhibitor-aware idle notification (`get_idle_notification`); honors `zwp_idle_inhibitor_v1`.
  ext_idle_notification_v1* createIdleNotification(std::uint32_t timeoutMs) const;
  /// Input-only idle notification (`get_input_idle_notification`, notifier v2); ignores idle inhibitors.
  /// Returns null when the compositor's notifier is older than v2.
  ext_idle_notification_v1* createInputIdleNotification(std::uint32_t timeoutMs) const;

private:
  void notifyIdleCapabilitiesReady();

  WaylandConnection& m_connection;
  ext_session_lock_manager_v1* m_sessionLockManager = nullptr;
  ext_idle_notifier_v1* m_idleNotifier = nullptr;
  zwp_idle_inhibit_manager_v1* m_idleInhibitManager = nullptr;
  zwlr_gamma_control_manager_v1* m_gammaControlManager = nullptr;
  ChangeCallback m_idleCapabilitiesReadyCallback;
  ForeignIdleNotifier* m_foreignIdleNotifier = nullptr;
  ForeignGammaControl* m_foreignGamma = nullptr;
};
