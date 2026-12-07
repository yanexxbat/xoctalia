#pragma once

#include "wayland/popup_parent_attach.h"
#include "wayland/popup_window.h"
#include "wayland/surface.h"

#include <cstdint>
#include <functional>
#include <memory>

struct wl_output;
struct xdg_popup;
struct xdg_surface;

// The PopupWindow overrides that only forward to Surface keep code that holds a PopupWindow on the exact Wayland path.
class PopupSurface : public Surface, public PopupWindow {
public:
  explicit PopupSurface(WaylandConnection& connection);
  ~PopupSurface() override;

  // Same std::function types in both bases.
  using ConfigureCallback = PopupWindow::ConfigureCallback;
  using PrepareFrameCallback = PopupWindow::PrepareFrameCallback;
  using UpdateCallback = PopupWindow::UpdateCallback;
  using FrameTickCallback = PopupWindow::FrameTickCallback;
  using ScaleChangedCallback = PopupWindow::ScaleChangedCallback;

  using Surface::initialize;
  bool initialize() override { return false; }
  // Creates the popup without an xdg parent and lets attachToParent assign one.
  bool initialize(const PopupParentAttach& attachToParent, wl_output* output, PopupSurfaceConfig config) override;
  bool initializeAsChild(xdg_surface* parentXdgSurface, wl_output* output, PopupSurfaceConfig config) override;

  // PopupWindow: Surface forwards
  bool isRunning() const noexcept override { return Surface::isRunning(); }
  void setConfigureCallback(ConfigureCallback callback) override { Surface::setConfigureCallback(std::move(callback)); }
  void setPrepareFrameCallback(PrepareFrameCallback callback) override {
    Surface::setPrepareFrameCallback(std::move(callback));
  }
  void setUpdateCallback(UpdateCallback callback) override { Surface::setUpdateCallback(std::move(callback)); }
  void setFrameTickCallback(FrameTickCallback callback) override { Surface::setFrameTickCallback(std::move(callback)); }
  void setScaleChangedCallback(ScaleChangedCallback callback) override {
    Surface::setScaleChangedCallback(std::move(callback));
  }
  void setAnimationManager(AnimationManager* manager) noexcept override { Surface::setAnimationManager(manager); }
  void setSceneRoot(Node* root) override { Surface::setSceneRoot(root); }
  void setRenderContext(RenderContext* context) override { Surface::setRenderContext(context); }
  void setOverlayNode(Node* node) override { Surface::setOverlayNode(node); }
  RenderContext* renderContext() const noexcept override { return Surface::renderContext(); }
  RenderTarget& renderTarget() noexcept override { return Surface::renderTarget(); }
  wl_surface* wlSurface() const noexcept override { return Surface::wlSurface(); }
  std::uint32_t width() const noexcept override { return Surface::width(); }
  std::uint32_t height() const noexcept override { return Surface::height(); }
  void setInputRegion(const std::vector<InputRect>& rects) override { Surface::setInputRegion(rects); }
  void requestUpdate() override { Surface::requestUpdate(); }
  void requestUpdateOnly() override { Surface::requestUpdateOnly(); }
  void requestLayout() override { Surface::requestLayout(); }
  void requestRedraw() override { Surface::requestRedraw(); }
  void requestFrameTick() override { Surface::requestFrameTick(); }
  void renderNow() override { Surface::renderNow(); }
  // When commit is false, the geometry change (size, viewport destination, reposition) is left
  // pending on the wl_surface so the caller can publish it atomically with the next rendered
  // buffer. Committing here with the previous buffer still attached makes the compositor scale
  // that stale buffer to the new geometry (visible as a stretched popup on NVIDIA).
  bool resize(std::uint32_t width, std::uint32_t height, bool commit = true) override;
  bool repositionAnchor(const PopupSurfaceConfig& anchorConfig, bool commit = true) override;

  void setDismissedCallback(std::function<void()> callback) override;

  xdg_surface* xdgSurface() const noexcept override { return m_xdgSurface; }
  std::int32_t configuredX() const noexcept override { return m_configuredX; }
  std::int32_t configuredY() const noexcept override { return m_configuredY; }

  static void handleXdgSurfaceConfigure(void* data, xdg_surface* surface, std::uint32_t serial);
  static void handlePopupConfigure(
      void* data, xdg_popup* popup, std::int32_t x, std::int32_t y, std::int32_t width, std::int32_t height
  );
  static void handlePopupDone(void* data, xdg_popup* popup);
  static void handlePopupRepositioned(void* data, xdg_popup* popup, std::uint32_t token);

private:
  void destroyRoleObjects();
  // Decide whether to take xdg_popup_grab vs. enroll in the active focus_grab
  // host. Sets m_enrolledInGrabHost when we registered with the host.
  void wireGrab();
  void unenrollFromGrabHost();

  PopupSurfaceConfig m_config;
  xdg_surface* m_xdgSurface = nullptr;
  xdg_popup* m_popup = nullptr;
  std::function<void()> m_dismissedCallback;
  std::uint32_t m_pendingWidth = 0;
  std::uint32_t m_pendingHeight = 0;
  std::uint32_t m_repositionToken = 0;
  std::int32_t m_configuredX = 0;
  std::int32_t m_configuredY = 0;
  bool m_enrolledInGrabHost = false;
  // Set false by the destructor. The init roundtrip re-enters event dispatch and can
  // destroy this popup mid-init; a captured copy of this token lets init detect that
  // and avoid touching freed `this`.
  std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
