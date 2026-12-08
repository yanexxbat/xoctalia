#pragma once

#include "core/input/input_events.h"
#include "core/input/input_rect.h"
#include "core/timer_manager.h"
#include "render/render_target.h"
#include "x11/x11_connection.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class AnimationManager;
class Node;
class RenderContext;

// What kind of shell window an X11Surface is. Mirrors the layer-shell layers on X11:
//  Dock     bar: _NET_WM_WINDOW_TYPE_DOCK, reserves space with _NET_WM_STRUT_PARTIAL (needs exclusiveZone > 0,
//           otherwise it becomes override-redirect so dwm-like WMs don't tile it)
//  Desktop  wallpaper / desktop widgets: override-redirect, kept at the bottom of the stack
//  Overlay  panels, launcher, OSDs, toasts: override-redirect, on top
//  Popup    menus and tooltips: override-redirect, on top
//  Normal   a regular managed window (settings)
enum class X11SurfaceRole : std::uint8_t {
  Dock,
  Desktop,
  Overlay,
  Popup,
  Normal,
};

// Same bit values as LayerShellAnchor so shell placement code can be shared.
namespace X11Anchor {
  inline constexpr std::uint32_t Top = 1;
  inline constexpr std::uint32_t Bottom = 2;
  inline constexpr std::uint32_t Left = 4;
  inline constexpr std::uint32_t Right = 8;
} // namespace X11Anchor

enum class X11Keyboard : std::uint8_t {
  None,
  // A click inside the window gives it input focus (XSetInputFocus). The window manager takes focus back when the
  // user clicks or (focus-follows-mouse) enters a client, like layer-shell on-demand focus. dwm/VXWM only watch
  // FocusIn on their own clients, so they don't fight an override-redirect window for it, but they also don't take it
  // back when the user returns to the client that was already selected; so a click outside the window (seen through
  // XInput2 raw events) hands focus back to _NET_ACTIVE_WINDOW.
  OnDemand,
  // Grabs the keyboard while mapped (launcher, lock screen). dwm-like WMs re-focus their own client on
  // FocusIn, so a grab is the only reliable way for an unmanaged window to receive keys.
  Exclusive,
};

// Geometry follows wlr-layer-shell rules, in logical pixels: a zero extent needs anchors on both sides of that axis
// and stretches to the monitor minus margins; anchoring one side pins it there; no anchor centers it.
struct X11SurfaceConfig {
  X11SurfaceRole role = X11SurfaceRole::Dock;
  std::string name = "noctalia";    // WM_NAME / _NET_WM_NAME and WM_CLASS instance (compositor rules key on it)
  std::string wmClass = "noctalia"; // WM_CLASS class
  std::string title;                // WM_NAME / _NET_WM_NAME when set (Normal windows); otherwise `name`
  std::uint32_t anchor = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::int32_t exclusiveZone = 0; // > 0: space reserved on the single anchored edge (plus that edge's margin)
  std::int32_t marginTop = 0;
  std::int32_t marginRight = 0;
  std::int32_t marginBottom = 0;
  std::int32_t marginLeft = 0;
  X11Keyboard keyboard = X11Keyboard::None;
};

// An ARGB X window rendered by the shared RenderContext, with the same per-frame phase contract as the Wayland
// Surface: requestUpdate/Layout/Redraw/FrameTick schedule PrepareFrame -> Update -> Layout -> Render.
// X11 has no frame callback, so after every render the surface waits one refresh interval of its monitor before the
// next frame; with nothing to do it stays idle (no timers, no wakeups). The compositor does vsync.
class X11Surface final : public X11WindowEventSink {
public:
  using ConfigureCallback = std::function<void(std::uint32_t width, std::uint32_t height)>;
  using PrepareFrameCallback = std::function<void(bool needsUpdate, bool needsLayout)>;
  using UpdateCallback = std::function<void()>;
  using FrameTickCallback = std::function<void(float deltaMs)>;
  using PointerCallback = std::function<void(const PointerEvent& event)>;
  using KeyboardCallback = std::function<void(const KeyboardEvent& event)>;
  using FocusCallback = std::function<void(bool focused)>;
  using ClosedCallback = std::function<void()>;

  X11Surface(X11Connection& connection, X11SurfaceConfig config);
  ~X11Surface() override;

  X11Surface(const X11Surface&) = delete;
  X11Surface& operator=(const X11Surface&) = delete;

  // Creates and maps the window on the given monitor (X11Monitor::id). The configure callback runs before mapping.
  bool initialize(std::uint32_t monitorId);
  [[nodiscard]] bool isRunning() const noexcept { return m_running; }

  void setConfigureCallback(ConfigureCallback callback) { m_configureCallback = std::move(callback); }
  void setPrepareFrameCallback(PrepareFrameCallback callback) { m_prepareFrameCallback = std::move(callback); }
  void setUpdateCallback(UpdateCallback callback) { m_updateCallback = std::move(callback); }
  void setFrameTickCallback(FrameTickCallback callback) { m_frameTickCallback = std::move(callback); }
  void setPointerEventCallback(PointerCallback callback) { m_pointerCallback = std::move(callback); }
  void setKeyboardEventCallback(KeyboardCallback callback) { m_keyboardCallback = std::move(callback); }
  void setFocusCallback(FocusCallback callback) { m_focusCallback = std::move(callback); }
  void setClosedCallback(ClosedCallback callback) { m_closedCallback = std::move(callback); }
  // Normal windows: the window manager asked to close the window (WM_DELETE_WINDOW). Without a callback nothing
  // happens; the owner decides (it usually destroys the surface, never from inside this callback).
  void setCloseRequestCallback(std::function<void()> callback) { m_closeRequestCallback = std::move(callback); }
  // Normal windows: minimum size in logical pixels (WM_NORMAL_HINTS).
  void setMinSize(std::uint32_t width, std::uint32_t height);
  // Normal windows: let the window manager move the window with the pointer (_NET_WM_MOVERESIZE) while `button`
  // (X button number) is held. Window managers without the hint ignore it.
  void beginMove(std::uint32_t button);
  // Like a Wayland frame callback: runs one refresh interval after a rendered frame.
  void setFrameDoneCallback(std::function<void()> callback) { m_frameDoneCallback = std::move(callback); }

  void setRenderContext(RenderContext* context);
  void setSceneRoot(Node* root);
  void setOverlayNode(Node* node) { m_overlayNode = node; }
  void setAnimationManager(AnimationManager* manager) noexcept { m_animationManager = manager; }
  void setHoldFirstFrameForPendingContent(bool hold) noexcept { m_holdFirstFrameForPendingContent = hold; }
  // No frame is drawn until `gate` returns true (checked whenever a frame would be drawn); the window stays empty.
  void holdFirstFrameUntil(std::function<bool()> gate) { m_firstFrameGate = std::move(gate); }

  void requestUpdate();
  void requestUpdateOnly();
  void requestLayout();
  void requestRedraw();
  void requestFrameTick();
  void renderNow();

  // Placement, in logical pixels. Each call re-applies geometry (and struts) at once.
  void requestSize(std::uint32_t width, std::uint32_t height);
  void setTitle(const std::string& title);
  void setWmClass(const std::string& wmClass);
  void setAnchorAndSize(std::uint32_t anchor, std::uint32_t width, std::uint32_t height);
  void setMargins(std::int32_t top, std::int32_t right, std::int32_t bottom, std::int32_t left);
  void setExclusiveZone(std::int32_t exclusiveZone);
  // Re-reads the monitor after a RandR change; closes the surface if its monitor is gone.
  void syncMonitor();
  // Absolute placement in root pixels (popups), replacing the anchor rules. Applied at once on a live window.
  void setFixedGeometry(std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height);
  [[nodiscard]] std::int32_t rootX() const noexcept { return m_geometry.x; }
  // The window's current root position from the server (pixels). For managed windows, which the WM moves and may
  // reparent; shell windows know theirs (rootX/rootY).
  [[nodiscard]] std::pair<std::int32_t, std::int32_t> queryRootPosition() const;
  [[nodiscard]] std::int32_t rootY() const noexcept { return m_geometry.y; }
  [[nodiscard]] std::uint32_t pixelWidth() const noexcept { return m_geometry.width; }
  [[nodiscard]] std::uint32_t pixelHeight() const noexcept { return m_geometry.height; }

  void setKeyboardInteractivity(X11Keyboard mode);
  // An X client holds one keyboard grab: when another window of ours grabbed and let go (a menu over a launcher),
  // an Exclusive surface takes the grab back with this.
  void reacquireKeyboardGrab();
  // Empty rects = the whole window accepts input. Coordinates are surface-local logical pixels.
  void setInputRegion(const std::vector<InputRect>& rects);
  void setClickThrough(bool clickThrough);
  void setVisible(bool visible);
  void setCursorShape(std::uint32_t shape);
  // Changes the role of a mapped window between the override-redirect roles (Desktop, Overlay, Popup, a Dock without
  // exclusive zone): window type, state and stacking follow. Switching to or from a managed role needs a new window
  // and is refused (returns false).
  bool setRole(X11SurfaceRole role);
  // Desktop-role windows normally go to the very bottom of the stack; with a sibling set they stay directly above it
  // instead (desktop widgets above the wallpaper). Applied now and on every later restack.
  void setStackAboveSibling(xcb_window_t sibling);

  [[nodiscard]] RenderTarget& renderTarget() noexcept { return m_renderTarget; }
  [[nodiscard]] RenderContext* renderContext() const noexcept { return m_renderContext; }
  [[nodiscard]] std::uint32_t width() const noexcept { return m_width; }
  [[nodiscard]] std::uint32_t height() const noexcept { return m_height; }
  [[nodiscard]] float scale() const noexcept { return m_scale; }
  [[nodiscard]] xcb_window_t window() const noexcept { return m_window; }
  [[nodiscard]] std::uint32_t monitorId() const noexcept { return m_monitorId; }
  [[nodiscard]] const X11SurfaceConfig& config() const noexcept { return m_config; }
  [[nodiscard]] bool overrideRedirect() const noexcept;
  [[nodiscard]] bool mapped() const noexcept { return m_mapped; }
  // True when the root-coordinate point lies inside the window (its rectangle, not its input shape).
  [[nodiscard]] bool containsRootPoint(std::int32_t x, std::int32_t y) const noexcept {
    return m_window != XCB_WINDOW_NONE
        && x >= m_geometry.x
        && y >= m_geometry.y
        && x < m_geometry.x + static_cast<std::int32_t>(m_geometry.width)
        && y < m_geometry.y + static_cast<std::int32_t>(m_geometry.height);
  }
  [[nodiscard]] std::uint64_t renderCount() const noexcept { return m_renderCount; }

  // X11WindowEventSink
  void onX11Expose() override;
  void onX11Configure(std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height) override;
  void onX11MapState(bool mapped) override;
  void onX11Pointer(const PointerEvent& event) override;
  void onX11Key(const KeyboardEvent& event) override;
  void onX11Focus(bool focused) override;
  void onX11Destroyed() override;
  void onX11CloseRequest() override;

private:
  struct PixelGeometry {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
  };

  [[nodiscard]] PixelGeometry computeGeometry(const X11Monitor& monitor) const;
  [[nodiscard]] std::uint32_t toPixels(std::int32_t logical) const noexcept;
  void applyGeometry();
  void applyStrut();
  void applyInputShape();
  void setWindowProperties();
  void restack();
  void updateLogicalSize(std::uint32_t pixelWidth, std::uint32_t pixelHeight);
  void grabKeyboard();
  void releaseKeyboard();
  void takeFocus(std::uint32_t time);
  void returnFocus();
  void watchOutsideClicks(bool watch);
  void close();
  void destroyWindow();

  void kick();
  void processWork(bool fromFrameTimer);
  void preparePendingFrame();
  bool render(); // false when nothing could be drawn (no target, unmapped)
  bool holdForPendingContent();
  bool ensureRenderTarget();
  void armFrameTimer();
  [[nodiscard]] std::chrono::milliseconds frameInterval() const;

  X11Connection& m_connection;
  X11SurfaceConfig m_config;
  xcb_window_t m_window = XCB_WINDOW_NONE;
  std::uint32_t m_monitorId = 0;
  PixelGeometry m_geometry;
  float m_scale = 1.0F;
  std::uint32_t m_width = 0;
  std::uint32_t m_height = 0;
  bool m_running = false;
  bool m_mapped = false;
  bool m_visible = true;
  bool m_keyboardGrabbed = false;
  bool m_focused = false;
  std::uint64_t m_outsideClickListener = 0;
  bool m_clickThrough = false;
  std::vector<InputRect> m_inputRegion;
  Timer m_grabRetryTimer;
  int m_grabAttempts = 0;

  RenderContext* m_renderContext = nullptr;
  RenderTarget m_renderTarget;
  Node* m_sceneRoot = nullptr;
  Node* m_overlayNode = nullptr;
  AnimationManager* m_animationManager = nullptr;

  ConfigureCallback m_configureCallback;
  PrepareFrameCallback m_prepareFrameCallback;
  UpdateCallback m_updateCallback;
  FrameTickCallback m_frameTickCallback;
  PointerCallback m_pointerCallback;
  KeyboardCallback m_keyboardCallback;
  FocusCallback m_focusCallback;
  ClosedCallback m_closedCallback;
  std::function<void()> m_closeRequestCallback;
  std::uint32_t m_minWidth = 0;
  std::uint32_t m_minHeight = 0;
  std::function<void()> m_frameDoneCallback;
  bool m_frameDonePending = false;

  // Frame scheduling
  bool m_updateRequested = false;
  bool m_layoutRequested = false;
  bool m_redrawRequested = false;
  bool m_tickPending = false;
  bool m_nextFrameShouldTick = false;
  bool m_workQueued = false;
  bool m_inFrame = false;
  bool m_inPrepareFrame = false;
  bool m_firstFrameRendered = false;
  bool m_holdFirstFrameForPendingContent = true;
  std::uint64_t m_renderCount = 0;
  std::optional<PixelGeometry> m_fixedGeometry;
  xcb_window_t m_stackSibling = XCB_WINDOW_NONE;
  std::function<bool()> m_firstFrameGate;
  std::optional<std::chrono::steady_clock::time_point> m_pendingContentDeadline;
  Timer m_pendingContentTimer;
  Timer m_frameTimer;
  std::optional<std::chrono::steady_clock::time_point> m_lastFrameAt;
  std::shared_ptr<int> m_alive = std::make_shared<int>(0);
};
