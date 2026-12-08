#pragma once

#include "shell/surface/shell_layer_surface.h"
#include "wayland/surface.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

class BackgroundEffectGlobals;
class LayerShell;
struct ext_background_effect_surface_v1;

// The ShellLayerSurface overrides that only forward to Surface keep shell code that holds a ShellLayerSurface on the
// exact Wayland code path.
class LayerSurface : public Surface, public ShellLayerSurface {
public:
  LayerSurface(WaylandConnection& connection, LayerSurfaceConfig config);
  ~LayerSurface() override;

  bool initialize() override;
  bool initialize(wl_output* output) override;
  zwlr_layer_surface_v1* layerSurface() const noexcept override { return m_layerSurface; }

  // Same std::function types in both bases.
  using ConfigureCallback = ShellLayerSurface::ConfigureCallback;
  using PrepareFrameCallback = ShellLayerSurface::PrepareFrameCallback;
  using UpdateCallback = ShellLayerSurface::UpdateCallback;
  using FrameTickCallback = ShellLayerSurface::FrameTickCallback;
  using FirstFrameGate = ShellLayerSurface::FirstFrameGate;

  // ShellLayerSurface: Surface forwards
  bool isRunning() const noexcept override { return Surface::isRunning(); }
  void setConfigureCallback(ConfigureCallback callback) override { Surface::setConfigureCallback(std::move(callback)); }
  void setPrepareFrameCallback(PrepareFrameCallback callback) override {
    Surface::setPrepareFrameCallback(std::move(callback));
  }
  void setUpdateCallback(UpdateCallback callback) override { Surface::setUpdateCallback(std::move(callback)); }
  void setFrameTickCallback(FrameTickCallback callback) override { Surface::setFrameTickCallback(std::move(callback)); }
  void holdFirstFrameUntil(FirstFrameGate gate) override { Surface::holdFirstFrameUntil(std::move(gate)); }
  void setAnimationManager(AnimationManager* manager) noexcept override { Surface::setAnimationManager(manager); }
  void setSceneRoot(Node* root) override { Surface::setSceneRoot(root); }
  void setRenderContext(RenderContext* context) override { Surface::setRenderContext(context); }
  void setOverlayNode(Node* node) override { Surface::setOverlayNode(node); }
  RenderContext* renderContext() const noexcept override { return Surface::renderContext(); }
  RenderTarget& renderTarget() noexcept override { return Surface::renderTarget(); }
  void requestUpdate() override { Surface::requestUpdate(); }
  void requestUpdateOnly() override { Surface::requestUpdateOnly(); }
  void requestLayout() override { Surface::requestLayout(); }
  void requestRedraw() override { Surface::requestRedraw(); }
  void requestFrameTick() override { Surface::requestFrameTick(); }
  void renderNow() override { Surface::renderNow(); }
  void discardPendingFrameCallback() override { Surface::discardPendingFrameCallback(); }
  wl_surface* wlSurface() const noexcept override { return Surface::wlSurface(); }
  std::uint32_t width() const noexcept override { return Surface::width(); }
  float effectiveBufferScale() const noexcept override { return Surface::effectiveBufferScale(); }
  std::uint32_t bufferWidthFor(std::uint32_t logicalWidth) const noexcept override {
    return Surface::bufferWidthFor(logicalWidth);
  }
  std::uint32_t bufferHeightFor(std::uint32_t logicalHeight) const noexcept override {
    return Surface::bufferHeightFor(logicalHeight);
  }
  std::uint32_t height() const noexcept override { return Surface::height(); }
  void setInputRegion(const std::vector<InputRect>& rects) override { Surface::setInputRegion(rects); }
  void setOpaque(bool opaque) override { Surface::setOpaque(opaque); }

  // Requests a new surface size from the compositor. The compositor will
  // respond with a configure event, which triggers the configure callback.
  void requestSize(std::uint32_t width, std::uint32_t height) override;
  // Re-anchors the surface and sets its requested size in one commit. A 0 extent must be paired
  // with anchors on both edges of that axis, as layer-shell requires.
  void setAnchorAndSize(std::uint32_t anchor, std::uint32_t width, std::uint32_t height) override;
  void setLayer(LayerShellLayer layer) override;
  void setMargins(std::int32_t top, std::int32_t right, std::int32_t bottom, std::int32_t left) override;
  void setExclusiveZone(std::int32_t exclusiveZone) override;
  void setClickThrough(bool clickThrough) override;
  void setKeyboardInteractivity(LayerShellKeyboard mode) override;
  void setClosedCallback(std::function<void()> callback) override;
  // Asks the compositor to blur what lies behind rects (surface-local) when it supports blur. Empty rects mean no
  // blur while the shell keeps owning it, so compositor blur rules stay out.
  void setBlurRegion(const std::vector<InputRect>& rects) override;
  // Gives blur back to the compositor: its blur rules apply to the surface again. Only for compositor blur turned off.
  void releaseBlurEffect() override;
  // True when any rect covers at least one pixel of a `width` x `height` surface.
  // Rects are surface-local, so they may legitimately sit partly or fully outside.
  static bool regionIntersectsBounds(const std::vector<InputRect>& rects, std::uint32_t width, std::uint32_t height);
  LayerShellKeyboard keyboardInteractivity() const noexcept override { return m_config.keyboard; }
  std::uint32_t anchor() const noexcept override { return m_config.anchor; }
  std::int32_t marginTop() const noexcept override { return m_config.marginTop; }
  std::int32_t marginRight() const noexcept override { return m_config.marginRight; }
  std::int32_t marginBottom() const noexcept override { return m_config.marginBottom; }
  std::int32_t marginLeft() const noexcept override { return m_config.marginLeft; }

  static void handleConfigure(
      void* data, zwlr_layer_surface_v1* layerSurface, std::uint32_t serial, std::uint32_t width, std::uint32_t height
  );
  static void handleClosed(void* data, zwlr_layer_surface_v1* layerSurface);

private:
  void applyInputRegion();
  bool prepareBlurEffect();

  LayerShell& m_layerShell;
  BackgroundEffectGlobals& m_backgroundEffects;
  LayerSurfaceConfig m_config;
  zwlr_layer_surface_v1* m_layerSurface = nullptr;
  ext_background_effect_surface_v1* m_backgroundEffect = nullptr;
  std::function<void()> m_closedCallback;
  bool m_clickThrough = false;
};
