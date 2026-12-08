#pragma once

#include "capture/screencopy_capture.h"
#include "shell/surface/shell_layer_surface.h"
#include "shell/wayland/shell_globals.h"
#include "wayland/popup_window.h"
#include "wayland/wayland_connection.h"
#include "x11/x11_connection.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class X11LayerSurface;
class X11PopupSurface;
class X11ShellWindow;
class X11Toplevels;
class X11ToplevelSurface;
struct ext_foreign_toplevel_handle_v1;
class X11IdleNotifier;
class X11Clipboard;
class ClipboardService;
class VirtualKeyboardService;
class WaylandToplevels;
struct xdg_surface;
struct zwlr_layer_surface_v1;
struct KeyboardEvent;
struct PointerEvent;

// Runs the shell on an X server. Owns the X11 connection and presents it to the shell through the unconnected
// WaylandConnection (ForeignDisplaySource): RandR monitors become WaylandOutput records, X11 windows become
// ShellLayerSurfaces, and their input reaches the shell's existing pointer and keyboard callbacks. The wl_output* and
// wl_surface* values handed out are opaque identities (addresses of objects owned here), never Wayland objects.
class X11ShellBackend final : public ForeignDisplaySource, public ForeignGammaControl {
public:
  explicit X11ShellBackend(WaylandConnection& wayland);
  ~X11ShellBackend() override;

  X11ShellBackend(const X11ShellBackend&) = delete;
  X11ShellBackend& operator=(const X11ShellBackend&) = delete;

  // Connects to $DISPLAY, installs itself on the WaylandConnection and publishes the monitors.
  bool connect(std::string& error);

  [[nodiscard]] X11Connection& connection() noexcept { return m_x11; }
  [[nodiscard]] PollSource& pollSource() noexcept { return m_x11; }

  // Output identities.
  [[nodiscard]] wl_output* outputFor(std::uint32_t monitorId);
  [[nodiscard]] std::optional<std::uint32_t> monitorFor(wl_output* output) const;

  std::unique_ptr<ShellLayerSurface> createLayerSurface(LayerSurfaceConfig config);

  // Called for a button press outside every shell window while a keyboard-interactive surface (a panel) exists.
  // Wayland panels learn about such clicks through a fullscreen click shield; on X11 the press is seen through
  // XInput2 raw events and also reaches the window that was clicked.
  void setOutsideClickCallback(std::function<void()> callback) { m_outsideClickCallback = std::move(callback); }
  // Called after the XKB layout (group) changed, besides the seat's layout event.
  void setLayoutChangeListener(std::function<void()> listener) { m_layoutChangeListener = std::move(listener); }
  // Re-evaluates whether outside clicks need watching (surfaces added/removed, keyboard mode changed).
  void refreshOutsideClickWatch();

  std::unique_ptr<PopupWindow> createPopupWindow();

  // The shell's own idle inhibitors (caffeine): X11 has no protocol for them, so idle notifications honour this.
  void setIdleInhibited(bool inhibited);

  // Paste shortcuts for the shell's virtual keyboard service, through XTEST.
  void attachVirtualKeyboard(VirtualKeyboardService& service);

  // Connects the shell's clipboard service to the CLIPBOARD selection (idempotent).
  void attachClipboard(ClipboardService& service);

  // Starts feeding the window manager's application windows into the shell's toplevel model.
  void attachToplevels(WaylandToplevels& model);

  // Popup parents, by the identities X11LayerSurface::layerSurface() and X11PopupSurface::xdgSurface() hand out.
  [[nodiscard]] X11LayerSurface* layerSurfaceFor(zwlr_layer_surface_v1* identity) const;
  [[nodiscard]] X11PopupSurface* popupFor(xdg_surface* identity) const;
  [[nodiscard]] X11ToplevelSurface* toplevelFor(xdg_surface* identity) const;
  // The topmost Background-layer surface (wallpaper) on a monitor, if any.
  [[nodiscard]] X11LayerSurface* backgroundSurfaceFor(std::uint32_t monitorId) const;

  // Window capture for ImageCaptureGlobals: the X11 toplevel behind a handle of attachToplevels' model.
  std::optional<ScreencopyImage> captureToplevel(ext_foreign_toplevel_handle_v1* handle, std::string& error);
  // Screen capture for ScreencopyGlobals: the output (or a logical region of it), composed from the windows.
  std::optional<ScreencopyImage>
  captureOutput(wl_output* output, std::optional<LogicalRect> region, bool cursor, std::string& error);

  // Keeps override-redirect shell windows (overlays, panels, popups) above application windows, and lock surfaces
  // above everything: an application or fullscreen window the WM raises later would otherwise cover them (on Wayland
  // the overlay layer and the session lock guarantee this). Runs on every map/restack of a foreign top-level window.
  void restackShellWindows();
  void queueRestack();

  // Lock surfaces of the active X11SessionLock, in creation order.
  [[nodiscard]] std::vector<X11LayerSurface*> lockSurfaces() const;
  // Gives the keyboard grab back to the topmost mapped Exclusive surface (after a popup or the lock released it).
  void restoreKeyboardGrab();

  // Called by X11LayerSurface and X11PopupSurface.
  void registerSurface(X11ShellWindow& surface);
  void unregisterSurface(X11ShellWindow& surface);
  void attachSurfaceToOutput(X11ShellWindow& surface, wl_output* output);
  void onSurfacePointer(X11ShellWindow& surface, const PointerEvent& event);
  void onSurfaceKey(X11ShellWindow& surface, const KeyboardEvent& event);
  void onSurfaceFocus(X11ShellWindow& surface, bool focused);

  // ForeignDisplaySource
  [[nodiscard]] wl_surface* lastPointerSurface() const noexcept override { return m_pointerSurface; }
  [[nodiscard]] wl_surface* lastKeyboardSurface() const noexcept override { return m_keyboardSurface; }
  [[nodiscard]] std::uint32_t keyboardModifiers() const noexcept override { return m_x11.keyModifiers(); }
  [[nodiscard]] bool hasPointerPosition() const noexcept override { return m_pointerSurface != nullptr; }
  [[nodiscard]] double lastPointerX() const noexcept override { return m_pointerX; }
  [[nodiscard]] double lastPointerY() const noexcept override { return m_pointerY; }
  [[nodiscard]] std::uint32_t lastInputSerial() const noexcept override { return m_serial; }
  [[nodiscard]] std::string currentKeyboardLayoutName() const override { return m_x11.currentKeyboardLayoutName(); }
  [[nodiscard]] std::vector<std::string> keyboardLayoutNames() const override;
  [[nodiscard]] WaylandSeat::LockKeysState lockKeysState() const override;
  [[nodiscard]] double userIdleSeconds() const noexcept override { return 0.0; }
  void setCursorShape(std::uint32_t serial, std::uint32_t shape) override;
  void hideCursor(std::uint32_t serial) override;

  // ForeignGammaControl (night light through RandR)
  [[nodiscard]] std::uint32_t gammaSize(wl_output* output) override;
  bool setGamma(wl_output* output, const std::vector<std::uint16_t>& planarRamp) override;
  void restoreGamma(wl_output* output) override;

private:
  struct OutputIdentity {
    std::uint32_t monitorId = 0;
  };

  void publishOutputs();
  [[nodiscard]] X11ShellWindow* surfaceFor(wl_surface* identity) const;
  void onOutsideClick(std::int32_t x, std::int32_t y);

  WaylandConnection& m_wayland;
  X11Connection m_x11;
  // Kept for the backend's lifetime: a key must not be reused for another monitor while stale copies exist.
  std::unordered_map<std::uint32_t, std::unique_ptr<OutputIdentity>> m_outputIdentities;
  std::vector<X11ShellWindow*> m_surfaces; // creation order: later ones stack above earlier ones
  wl_surface* m_pointerSurface = nullptr;
  wl_surface* m_keyboardSurface = nullptr;
  double m_pointerX = 0.0;
  double m_pointerY = 0.0;
  std::uint32_t m_serial = 0;
  bool m_installed = false;
  std::function<void()> m_outsideClickCallback;
  std::function<void()> m_layoutChangeListener;
  bool onRootSubstructureEvent(const xcb_generic_event_t* event);
  std::uint64_t m_rootStackHook = 0;
  bool m_restackQueued = false;
  std::shared_ptr<int> m_alive = std::make_shared<int>(0);
  std::unique_ptr<X11Toplevels> m_toplevels;
  std::unique_ptr<X11IdleNotifier> m_idleNotifier;
  std::unique_ptr<X11Clipboard> m_clipboard;
  std::uint64_t m_outsideClickListener = 0;
};
