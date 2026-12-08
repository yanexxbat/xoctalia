#pragma once

#include "core/input/input_events.h"
#include "core/poll_source.h"
#include "core/timer_manager.h"
#include "render/native_handles.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <xcb/xcb.h>

struct _XDisplay;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;
struct xkb_compose_table;
struct xkb_compose_state;
struct xcb_cursor_context_t;

// One RandR 1.5 monitor (a logical monitor, possibly spanning several outputs).
struct X11Monitor {
  std::uint32_t id = 0; // RandR monitor name atom: stable across reconfigurations
  std::string name;     // e.g. "HDMI-1"
  std::int32_t x = 0;
  std::int32_t y = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t widthMm = 0;
  std::uint32_t heightMm = 0;
  bool primary = false;
  double refreshHz = 60.0;
  std::vector<std::uint32_t> outputs;

  bool operator==(const X11Monitor&) const = default;
};

// Receives the events of one X window. Registered by X11Surface.
class X11WindowEventSink {
public:
  virtual ~X11WindowEventSink() = default;
  virtual void onX11Expose() = 0;
  virtual void onX11Configure(std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height) = 0;
  virtual void onX11MapState(bool mapped) = 0;
  virtual void onX11Pointer(const PointerEvent& event) = 0;
  virtual void onX11Key(const KeyboardEvent& event) = 0;
  virtual void onX11Focus(bool focused) = 0;
  virtual void onX11Destroyed() = 0;
  // WM_PROTOCOLS / WM_DELETE_WINDOW from the window manager (managed windows only).
  virtual void onX11CloseRequest() {}
};

// X11 transport: an Xlib Display used only by EGL (its X11 platform needs one) and a separate XCB connection for
// everything else, read only by this class. Holds atoms, extension state, RandR monitors, keyboard state
// (xkbcommon-x11), XInput2 pointer input and cursors. It never knows about surfaces' content or the shell.
class X11Connection final : public PollSource {
public:
  struct Extensions {
    bool randr = false;     // >= 1.5 (GetMonitors)
    bool xinput2 = false;   // >= 2.2
    bool xfixes = false;    // >= 2.0
    bool composite = false; // >= 0.4
    bool shape = false;     // >= 1.1 (input shapes)
    bool xkb = false;
    std::uint8_t randrEventBase = 0;
    std::uint8_t xfixesEventBase = 0;
    std::uint8_t xkbEventBase = 0;
    std::uint8_t xinputOpcode = 0;
  };

  using ChangeCallback = std::function<void()>;
  using PropertyCallback = std::function<void(xcb_window_t window, xcb_atom_t atom)>;
  using GlobalButtonCallback = std::function<void(std::int32_t rootX, std::int32_t rootY)>;

  X11Connection();
  ~X11Connection() override;

  X11Connection(const X11Connection&) = delete;
  X11Connection& operator=(const X11Connection&) = delete;

  // Opens the display (nullptr = $DISPLAY). On failure returns false and fills `error`.
  bool connect(const char* displayName, std::string& error);
  void disconnect();
  [[nodiscard]] bool isConnected() const noexcept { return m_xcb != nullptr; }

  [[nodiscard]] _XDisplay* xlibDisplay() const noexcept { return m_display; }
  [[nodiscard]] xcb_connection_t* xcb() const noexcept { return m_xcb; }
  [[nodiscard]] xcb_screen_t* screen() const noexcept { return m_screen; }
  [[nodiscard]] int screenNumber() const noexcept { return m_screenNumber; }
  [[nodiscard]] xcb_window_t root() const noexcept;
  [[nodiscard]] const Extensions& extensions() const noexcept { return m_ext; }

  // Interned atom, cached. Unknown names are interned with one round trip.
  xcb_atom_t atom(std::string_view name);
  [[nodiscard]] std::string atomName(xcb_atom_t atom) const;

  // Window manager and compositor discovery.
  [[nodiscard]] std::string windowManagerName();
  [[nodiscard]] bool compositingManagerRunning() const noexcept { return m_compositorRunning; }

  // While a session lock holds the keyboard and pointer grabs, other windows of this client must neither take
  // nor release them (grabs belong to the client, so any ungrab would end the lock's grab).
  void setInputGrabsReserved(bool reserved) noexcept { m_inputGrabsReserved = reserved; }
  [[nodiscard]] bool inputGrabsReserved() const noexcept { return m_inputGrabsReserved; }
  void setCompositorChangeCallback(ChangeCallback callback) { m_compositorChangeCallback = std::move(callback); }

  // Monitors (RandR 1.5). Updated on RandR notifications; the callback runs after the list changed.
  [[nodiscard]] const std::vector<X11Monitor>& monitors() const noexcept { return m_monitors; }
  [[nodiscard]] const X11Monitor* findMonitor(std::uint32_t id) const noexcept;
  [[nodiscard]] const X11Monitor* primaryMonitor() const noexcept;
  [[nodiscard]] const X11Monitor* monitorAt(std::int32_t x, std::int32_t y) const noexcept;
  void setMonitorsChangedCallback(ChangeCallback callback) { m_monitorsChangedCallback = std::move(callback); }
  // Edges our own docks reserve on a monitor (pixels: top, right, bottom, left), i.e. their layer-shell exclusive
  // zones. Surfaces with exclusive zone 0 are placed in what is left; all zeros clears. The callback runs deferred,
  // once per burst of changes.
  void setReservation(xcb_window_t window, std::uint32_t monitorId, const std::array<std::int32_t, 4>& edges);
  [[nodiscard]] std::array<std::int32_t, 4> reservedEdges(std::uint32_t monitorId) const noexcept;
  void setReservationsChangedCallback(ChangeCallback callback) { m_reservationsChangedCallback = std::move(callback); }
  // Screen (root window) size in pixels.
  [[nodiscard]] std::uint32_t screenWidth() const noexcept;
  [[nodiscard]] std::uint32_t screenHeight() const noexcept;
  // UI scale from Xft.dpi (96 dpi = 1.0), overridable with <PREFIX>_X11_SCALE. X11 has no per-surface scale.
  [[nodiscard]] float uiScale() const noexcept { return m_uiScale; }

  // Handle for GlSharedContext::initialize(); it prefers EGL configs with an ARGB visual.
  [[nodiscard]] NativeDisplayHandle nativeDisplayHandle() const;
  // Visual of the renderer's EGLConfig (GlSharedContext::nativeVisualId()). X11Surface creates its windows with it;
  // 0 = the root visual.
  void setRenderVisual(std::uint32_t visualId) noexcept { m_renderVisual = visualId; }
  [[nodiscard]] std::uint32_t renderVisual() const noexcept;

  // Visuals. A 32-bit TrueColor visual is needed for translucent windows under a compositor.
  [[nodiscard]] bool isArgbVisual(std::uint32_t visualId) const noexcept;
  [[nodiscard]] std::uint8_t visualDepth(std::uint32_t visualId) const noexcept;
  xcb_colormap_t colormapFor(std::uint32_t visualId);

  // Window event routing.
  void registerWindow(xcb_window_t window, X11WindowEventSink* sink);
  void unregisterWindow(xcb_window_t window);
  // Selects XInput2 pointer events (or core events without XI2) on a window.
  void selectPointerInput(xcb_window_t window);

  // Windows of other clients (application windows tracked for the taskbar): property changes, moves/resizes and
  // destruction are reported through the callback. Watching selects the events on that window for this connection.
  enum class ForeignWindowEvent : std::uint8_t { Property, Configure, Destroyed };
  using ForeignWindowCallback = std::function<void(xcb_window_t window, ForeignWindowEvent event, xcb_atom_t atom)>;
  void setForeignWindowCallback(ForeignWindowCallback callback) { m_foreignWindowCallback = std::move(callback); }
  void watchForeignWindow(xcb_window_t window);
  void unwatchForeignWindow(xcb_window_t window);

  // Raw event hooks (selections for the clipboard): called before the built-in handling; a hook returns true when it
  // consumed the event.
  using EventHook = std::function<bool(const xcb_generic_event_t* event)>;
  std::uint64_t addEventHook(EventHook hook);
  void removeEventHook(std::uint64_t token);
  // An unmapped InputOnly window with PropertyChange selected, owned by this connection (selection owner/requestor).
  xcb_window_t createHelperWindow();
  void destroyHelperWindow(xcb_window_t window);
  // Largest single ChangeProperty payload this server takes, in bytes (bigger transfers need INCR).
  [[nodiscard]] std::size_t maxPropertyBytes() const;

  // PropertyNotify on the root window (EWMH state, window manager IPC). Returns a token for removal.
  std::uint64_t addRootPropertyListener(PropertyCallback callback);
  void removeRootPropertyListener(std::uint64_t token);

  // Any button press anywhere on the screen (XInput2 raw events, so it also sees clicks on other clients), with the
  // pointer position in root coordinates. Wheel buttons are ignored. Selected on the root window only while at least
  // one listener exists. Without XInput2 no events arrive: check globalButtonEventsAvailable().
  std::uint64_t addGlobalButtonListener(GlobalButtonCallback callback);
  void removeGlobalButtonListener(std::uint64_t token);
  [[nodiscard]] bool globalButtonEventsAvailable() const noexcept { return m_ext.xinput2; }

  // Keyboard.
  [[nodiscard]] std::uint32_t keyModifiers() const noexcept;
  [[nodiscard]] std::string currentKeyboardLayoutName() const;
  [[nodiscard]] std::vector<std::string> keyboardLayoutNames() const;
  [[nodiscard]] int currentKeyboardLayoutIndex() const;
  // Locks the next XKB group (layout), wrapping around. False with a single layout or without XKB.
  bool cycleKeyboardLayout();
  // XKB state changes: the active layout (group) or the keymap changed, and/or the modifier mask changed.
  using KeyboardStateCallback = std::function<void(bool layoutChanged, bool modifiersChanged)>;
  void setKeyboardStateCallback(KeyboardStateCallback callback) { m_keyboardStateCallback = std::move(callback); }
  // User idle time through the XSync IDLETIME counter, event-driven: the callback gets true once input has been idle
  // for `timeout`, then false on the next input. Like ext-idle-notify, the watch counts from its creation: a user
  // already idle for longer than `timeout` is reported after another `timeout` without input, not at once.
  // Returns 0 when the server has no IDLETIME counter.
  using IdleCallback = std::function<void(bool idle)>;
  std::uint64_t addIdleWatch(std::chrono::milliseconds timeout, IdleCallback callback);
  void removeIdleWatch(std::uint64_t id);
  [[nodiscard]] bool idleWatchesAvailable();

  // Gamma ramps of a monitor's CRTCs (RandR). Ramps are planar (red, green, blue). The first set saves the CRTCs'
  // ramps; restoreMonitorGamma() writes them back. Ramps are resampled to each CRTC's size.
  [[nodiscard]] std::uint32_t monitorGammaSize(std::uint32_t monitorId);
  bool setMonitorGamma(std::uint32_t monitorId, const std::vector<std::uint16_t>& planarRamp);
  void restoreMonitorGamma(std::uint32_t monitorId);

  // Display power through DPMS: off forces standby-off on every monitor (any input wakes them); on forces them back
  // on. DPMS is enabled for the off request if it was disabled, and disabled again on the next on request.
  bool setDisplayPower(bool on);

  // Synthetic key presses through XTEST, for paste shortcuts: Linux input keycodes (KEY_*) pressed in order and
  // released in reverse. X keycodes are evdev's (Linux + 8).
  bool sendKeyChord(const std::vector<std::uint32_t>& linuxKeys);

  // Lock key LEDs from the XKB state (caps, num, scroll).
  struct LockKeys {
    bool capsLock = false;
    bool numLock = false;
    bool scrollLock = false;
  };
  [[nodiscard]] LockKeys lockKeys() const;

  // Cursor by wp_cursor_shape_device_v1 shape value (1 = default, 4 = pointer, 9 = text, ...).
  void setCursor(xcb_window_t window, std::uint32_t shape);
  // Invisible cursor over the window until the next setCursor().
  void hideCursor(xcb_window_t window);

  // Property helpers (synchronous; for startup and IPC reads, not per-frame paths).
  [[nodiscard]] std::optional<std::string> getStringProperty(xcb_window_t window, xcb_atom_t property);
  [[nodiscard]] std::vector<std::string> getStringListProperty(xcb_window_t window, xcb_atom_t property);
  [[nodiscard]] std::vector<std::uint32_t>
  getCardinalProperty(xcb_window_t window, xcb_atom_t property, xcb_atom_t type = XCB_ATOM_CARDINAL);

  // EWMH-style client message to the root window (SubstructureRedirect|SubstructureNotify), e.g. requests to the WM.
  void sendRootMessage(xcb_window_t window, xcb_atom_t type, const std::array<std::uint32_t, 5>& data);
  // True when the WM lists the atom in _NET_SUPPORTED.
  [[nodiscard]] bool windowManagerSupports(std::string_view atomName);

  void flush();
  // Round trip: when it returns, the server has processed every earlier request on this connection, so the EGL
  // (Xlib) connection can use a window created here.
  void sync();
  // Processes every event already read from the connection, plus any newly readable ones.
  void dispatchEvents();

  // PollSource
  int pollTimeoutMs() const override;
  void dispatch(const std::vector<pollfd>& fds, std::size_t startIdx) override;

protected:
  void doAddPollFds(std::vector<pollfd>& fds) override;

private:
  struct ScrollValuator {
    std::uint16_t number = 0;
    bool vertical = true;
    double increment = 1.0;
    std::optional<double> last;
  };

  bool initExtensions(std::string& error);
  void initAtomCache();
  void initVisuals();
  void initKeyboard();
  void reloadKeymap();
  void initCompositorWatch();
  void updateCompositorOwner();
  void initUiScale();
  void refreshMonitors();
  void scheduleMonitorRefresh();
  void queryScrollValuators();
  void selectRootXInputEvents();

  void handleEvent(xcb_generic_event_t* event);
  void handleXInputEvent(xcb_ge_generic_event_t* event);
  void handleXkbEvent(xcb_generic_event_t* event);
  void handleKey(xcb_window_t window, xcb_keycode_t keycode, bool pressed, std::uint32_t time);
  X11WindowEventSink* sinkFor(xcb_window_t window) const;

  _XDisplay* m_display = nullptr;
  xcb_connection_t* m_xcb = nullptr;
  xcb_screen_t* m_screen = nullptr;
  int m_screenNumber = 0;
  Extensions m_ext;

  std::unordered_map<std::string, xcb_atom_t> m_atoms;
  std::unordered_map<std::uint32_t, std::uint8_t> m_visualDepths;
  std::unordered_map<std::uint32_t, xcb_colormap_t> m_colormaps;
  std::vector<std::uint32_t> m_argbVisuals;
  std::uint32_t m_renderVisual = 0;

  std::vector<X11Monitor> m_monitors;
  ChangeCallback m_monitorsChangedCallback;
  bool m_monitorRefreshQueued = false;
  struct Reservation {
    std::uint32_t monitorId = 0;
    std::array<std::int32_t, 4> edges{};
  };
  std::unordered_map<xcb_window_t, Reservation> m_reservations;
  ChangeCallback m_reservationsChangedCallback;
  bool m_reservationsChangeQueued = false;
  void scheduleReservationsChanged();
  float m_uiScale = 1.0F;

  bool m_compositorRunning = false;
  bool m_inputGrabsReserved = false;
  xcb_atom_t m_compositorSelection = XCB_ATOM_NONE;
  ChangeCallback m_compositorChangeCallback;

  std::unordered_map<xcb_window_t, X11WindowEventSink*> m_sinks;
  std::vector<std::pair<std::uint64_t, PropertyCallback>> m_rootPropertyListeners;
  ForeignWindowCallback m_foreignWindowCallback;
  std::vector<std::pair<std::uint64_t, EventHook>> m_eventHooks;
  std::vector<std::pair<std::uint64_t, GlobalButtonCallback>> m_globalButtonListeners;
  std::uint64_t m_nextListenerToken = 1;

  // Keyboard
  xkb_context* m_xkbContext = nullptr;
  xkb_keymap* m_xkbKeymap = nullptr;
  xkb_state* m_xkbState = nullptr;
  xkb_compose_table* m_composeTable = nullptr;
  xkb_compose_state* m_composeState = nullptr;
  std::int32_t m_coreKeyboardId = -1;
  std::vector<bool> m_keysDown;
  KeyboardStateCallback m_keyboardStateCallback;

  // XSync idle watches
  struct IdleWatch {
    std::uint64_t id = 0;
    std::uint32_t alarm = 0;
    std::int64_t timeoutMs = 0;
    bool idle = false;
    // Created while the user was already idle past the timeout: waiting for either the next input (the alarm) or a
    // full timeout from creation (the timer), whichever comes first.
    bool fresh = false;
    Timer freshTimer;
    IdleCallback callback;
  };
  bool initSync();
  // waitForInput: fire when IDLETIME drops to `value` or below (any input); otherwise when it reaches `value`.
  void armIdleAlarm(IdleWatch& watch, std::int64_t value, bool waitForInput, bool create);
  [[nodiscard]] std::optional<std::int64_t> currentIdleMs();
  void handleSyncAlarm(const xcb_generic_event_t* event);
  int m_syncState = 0; // 0 untried, 1 available, -1 unavailable
  std::uint8_t m_syncEventBase = 0;
  std::uint32_t m_idleCounter = 0;
  std::vector<std::unique_ptr<IdleWatch>> m_idleWatches;

  // RandR gamma
  [[nodiscard]] std::vector<std::uint32_t> crtcsOfMonitor(std::uint32_t monitorId);
  std::unordered_map<std::uint32_t, std::vector<std::uint16_t>> m_savedGamma; // crtc -> planar ramps
  bool m_dpmsEnabledByUs = false;
  std::uint64_t m_nextIdleWatchId = 1;

  // Pointer (XInput2 smooth scrolling)
  std::vector<ScrollValuator> m_scrollValuators;

  // Cursors
  xcb_cursor_context_t* m_cursorContext = nullptr;
  std::unordered_map<std::uint32_t, xcb_cursor_t> m_cursors;
  std::unordered_map<xcb_window_t, std::uint32_t> m_windowCursorShape;

  // Events already pulled off the socket by a reply wait, handled on the next dispatch.
  mutable std::deque<xcb_generic_event_t*> m_queued;
  std::shared_ptr<int> m_alive = std::make_shared<int>(0);
};
