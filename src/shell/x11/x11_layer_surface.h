#pragma once

#include "shell/surface/shell_layer_surface.h"
#include "shell/x11/x11_shell_window.h"
#include "x11/x11_surface.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class X11ShellBackend;

// ShellLayerSurface on an X11 window (lib/x11 X11Surface). Layers map to X11 roles:
//   Background, Bottom        -> Desktop (override-redirect, below everything)
//   Top with exclusive zone   -> Dock (managed, _NET_WM_STRUT_PARTIAL; the WM keeps it out of tiling)
//   Top without, Overlay      -> Overlay (override-redirect, above windows)
// The role is fixed when the window is created; later layer changes switch only between override-redirect roles.
// Blur and opaque regions are left to the compositor (picom rules); there is no X11 protocol for them.
class X11LayerSurface final : public ShellLayerSurface, public X11ShellWindow {
public:
  X11LayerSurface(X11ShellBackend& backend, LayerSurfaceConfig config);
  ~X11LayerSurface() override;

  X11LayerSurface(const X11LayerSurface&) = delete;
  X11LayerSurface& operator=(const X11LayerSurface&) = delete;

  bool initialize(wl_output* output) override;
  [[nodiscard]] bool isRunning() const noexcept override { return m_surface.isRunning(); }

  void setConfigureCallback(ConfigureCallback callback) override;
  void setPrepareFrameCallback(PrepareFrameCallback callback) override;
  void setUpdateCallback(UpdateCallback callback) override;
  void setFrameTickCallback(FrameTickCallback callback) override;
  void setClosedCallback(std::function<void()> callback) override;
  void holdFirstFrameUntil(FirstFrameGate gate) override { m_surface.holdFirstFrameUntil(std::move(gate)); }

  void setAnimationManager(AnimationManager* manager) noexcept override { m_surface.setAnimationManager(manager); }
  void setSceneRoot(Node* root) override { m_surface.setSceneRoot(root); }
  void setRenderContext(RenderContext* context) override { m_surface.setRenderContext(context); }
  void setOverlayNode(Node* node) override { m_surface.setOverlayNode(node); }
  [[nodiscard]] RenderContext* renderContext() const noexcept override { return m_surface.renderContext(); }
  [[nodiscard]] RenderTarget& renderTarget() noexcept override { return m_surface.renderTarget(); }

  void requestUpdate() override { m_surface.requestUpdate(); }
  void requestUpdateOnly() override { m_surface.requestUpdateOnly(); }
  void requestLayout() override { m_surface.requestLayout(); }
  void requestRedraw() override { m_surface.requestRedraw(); }
  void requestFrameTick() override { m_surface.requestFrameTick(); }
  void renderNow() override { m_surface.renderNow(); }
  void discardPendingFrameCallback() override {}
  void setFrameDoneCallback(std::function<void()> callback) override {
    m_surface.setFrameDoneCallback(std::move(callback));
  }

  [[nodiscard]] wl_surface* wlSurface() const noexcept override;
  // An opaque identity here: popups parented to this surface name it through LayerSurfacePopupAttach. Shell code
  // that would call layer-shell requests on it first looks it up in LayerShell's registry, which holds only
  // Wayland surfaces.
  [[nodiscard]] zwlr_layer_surface_v1* layerSurface() const noexcept override;
  [[nodiscard]] std::uint32_t width() const noexcept override { return m_surface.width(); }
  [[nodiscard]] std::uint32_t height() const noexcept override { return m_surface.height(); }
  [[nodiscard]] float effectiveBufferScale() const noexcept override { return m_surface.scale(); }
  [[nodiscard]] std::uint32_t bufferWidthFor(std::uint32_t logicalWidth) const noexcept override {
    return static_cast<std::uint32_t>(std::lround(static_cast<float>(logicalWidth) * m_surface.scale()));
  }
  [[nodiscard]] std::uint32_t bufferHeightFor(std::uint32_t logicalHeight) const noexcept override {
    return static_cast<std::uint32_t>(std::lround(static_cast<float>(logicalHeight) * m_surface.scale()));
  }

  void setInputRegion(const std::vector<InputRect>& rects) override { m_surface.setInputRegion(rects); }
  void setOpaque(bool /*opaque*/) override {}

  void requestSize(std::uint32_t width, std::uint32_t height) override;
  void setAnchorAndSize(std::uint32_t anchor, std::uint32_t width, std::uint32_t height) override;
  void setLayer(LayerShellLayer layer) override;
  void setMargins(std::int32_t top, std::int32_t right, std::int32_t bottom, std::int32_t left) override;
  void setExclusiveZone(std::int32_t exclusiveZone) override;
  void setClickThrough(bool clickThrough) override { m_surface.setClickThrough(clickThrough); }
  void setKeyboardInteractivity(LayerShellKeyboard mode) override;
  void setBlurRegion(const std::vector<InputRect>& /*rects*/) override {}
  void releaseBlurEffect() override {}

  [[nodiscard]] LayerShellKeyboard keyboardInteractivity() const noexcept override { return m_config.keyboard; }
  [[nodiscard]] std::uint32_t anchor() const noexcept override { return m_config.anchor; }
  [[nodiscard]] std::int32_t marginTop() const noexcept override { return m_config.marginTop; }
  [[nodiscard]] std::int32_t marginRight() const noexcept override { return m_config.marginRight; }
  [[nodiscard]] std::int32_t marginBottom() const noexcept override { return m_config.marginBottom; }
  [[nodiscard]] std::int32_t marginLeft() const noexcept override { return m_config.marginLeft; }

  // X11ShellWindow
  [[nodiscard]] X11Surface& x11Surface() noexcept override { return m_surface; }
  [[nodiscard]] bool watchesOutsideClicks() const noexcept override {
    return m_config.keyboard != LayerShellKeyboard::None;
  }
  [[nodiscard]] const X11Surface& x11Surface() const noexcept { return m_surface; }
  [[nodiscard]] wl_output* output() const noexcept { return m_output; }
  [[nodiscard]] LayerShellLayer layer() const noexcept { return m_config.layer; }
  // Lock surfaces (X11SessionLock) stay above everything and own the input grabs while the session is locked.
  void markAsLockSurface() noexcept { m_lockSurface = true; }
  [[nodiscard]] bool isLockSurface() const noexcept override { return m_lockSurface; }

private:
  static X11SurfaceConfig toX11Config(const LayerSurfaceConfig& config);

  X11ShellBackend& m_backend;
  LayerSurfaceConfig m_config;
  X11Surface m_surface;
  wl_output* m_output = nullptr;
  ConfigureCallback m_configureCallback;
  std::function<void()> m_closedCallback;
  bool m_lockSurface = false;
  // Address used as this surface's wl_surface identity (see ForeignDisplaySource); never dereferenced.
  alignas(std::max_align_t) std::byte m_identity{};
  alignas(std::max_align_t) std::byte m_layerIdentity{};
};
