#pragma once

#include "shell/x11/x11_shell_window.h"
#include "wayland/toplevel_window.h"
#include "x11/x11_surface.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

class X11ShellBackend;

// ToplevelWindow on a managed X11 window (X11SurfaceRole::Normal): the window manager places, sizes, focuses and
// decorates it like any application window. WM_DELETE_WINDOW (Super+Q in VXWM) closes it; the interactive move asks
// the WM through _NET_WM_MOVERESIZE.
class X11ToplevelSurface final : public ToplevelWindow, public X11ShellWindow {
public:
  explicit X11ToplevelSurface(X11ShellBackend& backend);
  ~X11ToplevelSurface() override;

  X11ToplevelSurface(const X11ToplevelSurface&) = delete;
  X11ToplevelSurface& operator=(const X11ToplevelSurface&) = delete;

  bool initialize(wl_output* output, const ToplevelSurfaceConfig& config) override;
  [[nodiscard]] bool isRunning() const noexcept override { return m_surface.isRunning(); }

  void setClosedCallback(std::function<void()> callback) override { m_closedCallback = std::move(callback); }
  void setConfigureCallback(ConfigureCallback callback) override { m_configureCallback = std::move(callback); }
  void setPrepareFrameCallback(PrepareFrameCallback callback) override {
    m_surface.setPrepareFrameCallback(std::move(callback));
  }
  void setUpdateCallback(UpdateCallback callback) override { m_surface.setUpdateCallback(std::move(callback)); }
  void setOutputChangedCallback(OutputChangedCallback callback) override {
    m_outputChangedCallback = std::move(callback);
  }
  void setAnimationManager(AnimationManager* manager) noexcept override { m_surface.setAnimationManager(manager); }
  void setSceneRoot(Node* root) override { m_surface.setSceneRoot(root); }
  void setRenderContext(RenderContext* context) override { m_surface.setRenderContext(context); }
  [[nodiscard]] RenderTarget& renderTarget() noexcept override { return m_surface.renderTarget(); }

  void setMinSize(std::uint32_t minWidth, std::uint32_t minHeight) override { m_surface.setMinSize(minWidth, minHeight); }
  void beginMove(std::uint32_t serial) override;

  void requestUpdateOnly() override { m_surface.requestUpdateOnly(); }
  void requestLayout() override { m_surface.requestLayout(); }
  void requestRedraw() override { m_surface.requestRedraw(); }

  [[nodiscard]] wl_surface* wlSurface() const noexcept override;
  [[nodiscard]] xdg_surface* xdgSurface() const noexcept override;
  [[nodiscard]] std::uint32_t width() const noexcept override { return m_surface.width(); }
  [[nodiscard]] std::uint32_t height() const noexcept override { return m_surface.height(); }

  // X11ShellWindow: the window manager owns focus, so no outside-click watching.
  [[nodiscard]] X11Surface& x11Surface() noexcept override { return m_surface; }
  [[nodiscard]] bool watchesOutsideClicks() const noexcept override { return false; }
  [[nodiscard]] const X11Surface& x11Surface() const noexcept { return m_surface; }

private:
  void notifyClosed();

  X11ShellBackend& m_backend;
  X11Surface m_surface;
  wl_output* m_output = nullptr;
  ConfigureCallback m_configureCallback;
  OutputChangedCallback m_outputChangedCallback;
  std::function<void()> m_closedCallback;
  std::uint32_t m_lastButton = 1;
  std::shared_ptr<int> m_alive = std::make_shared<int>(0);
  // Addresses used as this window's wl_surface / xdg_surface identities (see ForeignDisplaySource); never dereferenced.
  alignas(std::max_align_t) std::byte m_identity{};
  alignas(std::max_align_t) std::byte m_xdgIdentity{};
};
