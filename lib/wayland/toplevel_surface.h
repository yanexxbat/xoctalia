#pragma once

#include "wayland/surface.h"
#include "wayland/toplevel_window.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

struct wl_array;
struct wl_output;
struct xdg_surface;
struct xdg_toplevel;

class ToplevelSurface : public Surface, public ToplevelWindow {
public:
  using ConfigureCallback = ToplevelWindow::ConfigureCallback;
  using PrepareFrameCallback = ToplevelWindow::PrepareFrameCallback;
  using UpdateCallback = ToplevelWindow::UpdateCallback;
  using OutputChangedCallback = ToplevelWindow::OutputChangedCallback;

  explicit ToplevelSurface(WaylandConnection& connection);
  ~ToplevelSurface() override;

  using Surface::initialize;
  bool initialize() override { return false; }
  bool initialize(wl_output* output, const ToplevelSurfaceConfig& config) override;

  void setClosedCallback(std::function<void()> callback) override;
  void setMinSize(std::uint32_t minWidth, std::uint32_t minHeight) override;
  void beginMove(std::uint32_t serial) override;

  // ToplevelWindow, forwarded to Surface.
  bool isRunning() const noexcept override { return Surface::isRunning(); }
  void setConfigureCallback(ConfigureCallback callback) override { Surface::setConfigureCallback(std::move(callback)); }
  void setPrepareFrameCallback(PrepareFrameCallback callback) override {
    Surface::setPrepareFrameCallback(std::move(callback));
  }
  void setUpdateCallback(UpdateCallback callback) override { Surface::setUpdateCallback(std::move(callback)); }
  void setOutputChangedCallback(OutputChangedCallback callback) override {
    Surface::setOutputChangedCallback(std::move(callback));
  }
  void setAnimationManager(AnimationManager* manager) noexcept override { Surface::setAnimationManager(manager); }
  void setSceneRoot(Node* root) override { Surface::setSceneRoot(root); }
  void setRenderContext(RenderContext* context) override { Surface::setRenderContext(context); }
  RenderTarget& renderTarget() noexcept override { return Surface::renderTarget(); }
  void requestUpdateOnly() override { Surface::requestUpdateOnly(); }
  void requestLayout() override { Surface::requestLayout(); }
  void requestRedraw() override { Surface::requestRedraw(); }
  wl_surface* wlSurface() const noexcept override { return Surface::wlSurface(); }
  std::uint32_t width() const noexcept override { return Surface::width(); }
  std::uint32_t height() const noexcept override { return Surface::height(); }
  void beginResize(std::uint32_t serial, std::uint32_t edges);
  void minimize();
  void toggleMaximized();
  void toggleFullscreen();
  void setTitle(const std::string& title);
  void showWindowMenu(std::uint32_t serial, std::int32_t x, std::int32_t y);
  // Stops the window and notifies its owner once; does not destroy this object.
  void close();

  // Borrowed role access. Register hooks before initialize(): created runs before the
  // initial commit, destroying before the role is released (also after failed initialization).
  // Hook owners must outlive the surface; destroying must not throw. Applications own
  // attached extension objects and must release them from destroying, not destroy the role.
  void setRoleLifecycleCallbacks(std::function<void(xdg_toplevel*)> created, std::function<void()> destroying);
  xdg_toplevel* xdgToplevel() const noexcept { return m_toplevel; }
  // Last state committed with xdg_surface.configure, visible to the configure callback.
  bool maximized() const noexcept { return m_maximized; }
  bool fullscreen() const noexcept { return m_fullscreen; }
  bool activated() const noexcept { return m_activated; }

  xdg_surface* xdgSurface() const noexcept override { return m_xdgSurface; }

  static void handleXdgSurfaceConfigure(void* data, xdg_surface* surface, std::uint32_t serial);
  static void handleToplevelConfigure(
      void* data, xdg_toplevel* toplevel, std::int32_t width, std::int32_t height, wl_array* states
  );
  static void handleToplevelClose(void* data, xdg_toplevel* toplevel);
  static void
  handleToplevelConfigureBounds(void* data, xdg_toplevel* toplevel, std::int32_t width, std::int32_t height);
  static void handleToplevelWmCapabilities(void* data, xdg_toplevel* toplevel, wl_array* capabilities);

private:
  void destroyRoleObjects();

  xdg_surface* m_xdgSurface = nullptr;
  xdg_toplevel* m_toplevel = nullptr;
  std::function<void()> m_closedCallback;
  std::function<void(xdg_toplevel*)> m_roleCreatedCallback;
  std::function<void()> m_roleDestroyingCallback;
  std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
  std::uint32_t m_pendingWidth = 0;
  std::uint32_t m_pendingHeight = 0;
  std::int32_t m_lastToplevelWidth = 0;
  std::int32_t m_lastToplevelHeight = 0;
  bool m_maximized = false, m_fullscreen = false, m_activated = false;
  bool m_pendingMaximized = false, m_pendingFullscreen = false, m_pendingActivated = false;
};
