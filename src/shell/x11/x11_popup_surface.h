#pragma once

#include "shell/x11/x11_shell_window.h"
#include "wayland/popup_window.h"
#include "x11/x11_surface.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

class X11ShellBackend;
struct zwlr_layer_surface_v1;

// PopupWindow on an override-redirect X11 window. There is no compositor-side positioner, so the popup places itself
// with xdg_positioner semantics: anchor point on the anchor rect, gravity, offset, then flip and slide to stay on the
// parent's monitor (resize adjustments are not applied). Parents are found by identity: a layer surface through
// LayerSurfacePopupAttach, a parent popup through its xdgSurface().
//
// Grabbing popups (menus) take the keyboard while open and are dismissed by a click outside every popup; the click
// also reaches the window under it, unlike an xdg_popup grab. Non-grabbing popups (tooltips) take no input focus.
class X11PopupSurface final : public PopupWindow, public X11ShellWindow {
public:
  explicit X11PopupSurface(X11ShellBackend& backend);
  ~X11PopupSurface() override;

  X11PopupSurface(const X11PopupSurface&) = delete;
  X11PopupSurface& operator=(const X11PopupSurface&) = delete;

  bool initialize(const PopupParentAttach& attachToParent, wl_output* output, PopupSurfaceConfig config) override;
  bool initializeAsChild(xdg_surface* parentXdgSurface, wl_output* output, PopupSurfaceConfig config) override;
  bool resize(std::uint32_t width, std::uint32_t height, bool commit = true) override;
  bool repositionAnchor(const PopupSurfaceConfig& anchorConfig, bool commit = true) override;
  void setDismissedCallback(std::function<void()> callback) override { m_dismissedCallback = std::move(callback); }
  [[nodiscard]] xdg_surface* xdgSurface() const noexcept override;
  [[nodiscard]] std::int32_t configuredX() const noexcept override { return m_configuredX; }
  [[nodiscard]] std::int32_t configuredY() const noexcept override { return m_configuredY; }

  [[nodiscard]] bool isRunning() const noexcept override { return m_surface.isRunning(); }
  void setConfigureCallback(ConfigureCallback callback) override {
    m_surface.setConfigureCallback(std::move(callback));
  }
  void setPrepareFrameCallback(PrepareFrameCallback callback) override {
    m_surface.setPrepareFrameCallback(std::move(callback));
  }
  void setUpdateCallback(UpdateCallback callback) override { m_surface.setUpdateCallback(std::move(callback)); }
  void setFrameTickCallback(FrameTickCallback callback) override {
    m_surface.setFrameTickCallback(std::move(callback));
  }
  // The X11 scale is fixed for the session, so this never fires.
  void setScaleChangedCallback(ScaleChangedCallback /*callback*/) override {}
  void setAnimationManager(AnimationManager* manager) noexcept override { m_surface.setAnimationManager(manager); }
  void setSceneRoot(Node* root) override { m_surface.setSceneRoot(root); }
  void setRenderContext(RenderContext* context) override { m_surface.setRenderContext(context); }
  void setOverlayNode(Node* node) override { m_surface.setOverlayNode(node); }
  [[nodiscard]] RenderContext* renderContext() const noexcept override { return m_surface.renderContext(); }
  [[nodiscard]] RenderTarget& renderTarget() noexcept override { return m_surface.renderTarget(); }
  [[nodiscard]] std::uint32_t width() const noexcept override { return m_surface.width(); }
  [[nodiscard]] std::uint32_t height() const noexcept override { return m_surface.height(); }
  void setInputRegion(const std::vector<InputRect>& rects) override { m_surface.setInputRegion(rects); }
  void requestUpdate() override { m_surface.requestUpdate(); }
  void requestUpdateOnly() override { m_surface.requestUpdateOnly(); }
  void requestLayout() override { m_surface.requestLayout(); }
  void requestRedraw() override { m_surface.requestRedraw(); }
  void requestFrameTick() override { m_surface.requestFrameTick(); }
  void renderNow() override { m_surface.renderNow(); }

  // PopupWindow and X11ShellWindow
  [[nodiscard]] wl_surface* wlSurface() const noexcept override;

  // X11ShellWindow
  [[nodiscard]] X11Surface& x11Surface() noexcept override { return m_surface; }
  [[nodiscard]] bool watchesOutsideClicks() const noexcept override { return m_registered && m_config.grab; }
  [[nodiscard]] bool isGrabbingPopup() const noexcept override { return m_registered && m_config.grab; }
  void dismissFromOutside() override;

private:
  struct ParentFrame {
    std::int32_t rootX = 0; // pixels
    std::int32_t rootY = 0;
    std::uint32_t monitorId = 0;
  };

  bool start(wl_output* output, const PopupSurfaceConfig& config);
  [[nodiscard]] std::optional<ParentFrame> parentFrame() const;
  // Computes the position from m_config and moves/resizes the window. False without a parent.
  bool place();

  X11ShellBackend& m_backend;
  X11Surface m_surface;
  PopupSurfaceConfig m_config;
  zwlr_layer_surface_v1* m_parentLayer = nullptr;
  xdg_surface* m_parentPopup = nullptr;
  xdg_surface* m_parentToplevel = nullptr; // a managed window (settings): its position is queried, the WM moves it
  std::int32_t m_configuredX = 0;
  std::int32_t m_configuredY = 0;
  bool m_registered = false;
  std::function<void()> m_dismissedCallback;
  // Addresses used as identities; never dereferenced.
  alignas(std::max_align_t) std::byte m_identity{};
  alignas(std::max_align_t) std::byte m_xdgIdentity{};
};
