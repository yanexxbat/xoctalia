#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

class AnimationManager;
class Node;
class RenderContext;
class RenderTarget;
class WaylandConnection;
struct wl_output;
struct wl_surface;
struct xdg_surface;

struct ToplevelSurfaceConfig {
  std::uint32_t width = 720;
  std::uint32_t height = 480;
  std::uint32_t minWidth = 0;
  std::uint32_t minHeight = 0;
  std::string title;
  std::string appId;
};

// A regular application window of the shell (the settings window): ToplevelSurface (xdg_toplevel) on Wayland, a
// managed X11 window from a foreign display backend. Same frame contract as Surface.
class ToplevelWindow {
public:
  using ConfigureCallback = std::function<void(std::uint32_t width, std::uint32_t height)>;
  using PrepareFrameCallback = std::function<void(bool needsUpdate, bool needsLayout)>;
  using UpdateCallback = std::function<void()>;
  using OutputChangedCallback = std::function<void(wl_output* output)>;

  virtual ~ToplevelWindow() = default;

  virtual bool initialize(wl_output* output, const ToplevelSurfaceConfig& config) = 0;
  [[nodiscard]] virtual bool isRunning() const noexcept = 0;

  // The window was closed by the user or the window manager; the owner destroys it (later, not from the callback).
  virtual void setClosedCallback(std::function<void()> callback) = 0;
  virtual void setConfigureCallback(ConfigureCallback callback) = 0;
  virtual void setPrepareFrameCallback(PrepareFrameCallback callback) = 0;
  virtual void setUpdateCallback(UpdateCallback callback) = 0;
  virtual void setOutputChangedCallback(OutputChangedCallback callback) = 0;
  virtual void setAnimationManager(AnimationManager* manager) noexcept = 0;
  virtual void setSceneRoot(Node* root) = 0;
  virtual void setRenderContext(RenderContext* context) = 0;
  [[nodiscard]] virtual RenderTarget& renderTarget() noexcept = 0;

  virtual void setMinSize(std::uint32_t minWidth, std::uint32_t minHeight) = 0;
  // Interactive move from a pointer press (the serial of that press on Wayland).
  virtual void beginMove(std::uint32_t serial) = 0;

  virtual void requestUpdateOnly() = 0;
  virtual void requestLayout() = 0;
  virtual void requestRedraw() = 0;

  // Identities: shell code keys keyboard/pointer focus on the wl_surface and parents popups to the xdg_surface. On X11
  // both are opaque keys the backend resolves.
  [[nodiscard]] virtual wl_surface* wlSurface() const noexcept = 0;
  [[nodiscard]] virtual xdg_surface* xdgSurface() const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t width() const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t height() const noexcept = 0;
};

// A ToplevelSurface when `connection` is connected to a compositor, otherwise the window made by the installed foreign
// factory (X11), or nullptr when there is neither.
std::unique_ptr<ToplevelWindow> createToplevelWindow(WaylandConnection& connection);
// True when createToplevelWindow can make a window (xdg-shell, or a foreign factory).
bool toplevelWindowsAvailable(const WaylandConnection& connection);

using ForeignToplevelWindowFactory = std::function<std::unique_ptr<ToplevelWindow>()>;
// Installed by a foreign display backend for its lifetime; pass {} to remove it.
void setForeignToplevelWindowFactory(ForeignToplevelWindowFactory factory);
