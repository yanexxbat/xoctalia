#pragma once

#include "core/input/input_rect.h"
#include "wayland/popup_parent_attach.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class AnimationManager;
class Node;
class RenderContext;
class RenderTarget;
class WaylandConnection;
struct wl_output;
struct wl_surface;
struct xdg_surface;

// xdg_positioner terms: anchor rect in parent-surface coordinates, anchor/gravity as xdg_positioner enum values,
// constraint adjustment bits (slide 1|2, flip 4|8, resize 16|32).
struct PopupSurfaceConfig {
  std::int32_t anchorX = 0;
  std::int32_t anchorY = 0;
  std::int32_t anchorWidth = 1;
  std::int32_t anchorHeight = 1;
  // Parent geometry the popup is constrained against (xdg_positioner.set_parent_size); 0 leaves it unset.
  std::int32_t parentWidth = 0;
  std::int32_t parentHeight = 0;
  std::uint32_t width = 1;
  std::uint32_t height = 1;
  std::uint32_t anchor = 0;
  std::uint32_t gravity = 0;
  std::uint32_t constraintAdjustment = 0;
  std::int32_t offsetX = 0;
  std::int32_t offsetY = 0;
  std::uint32_t serial = 0;
  bool grab = true;
  bool reactive = false;
};

// What popup owners (menus, tooltips, dropdowns) need from a popup, independent of the windowing system: the Surface
// frame contract plus xdg_popup placement. PopupSurface implements it with xdg_popup; the X11 backend with an
// override-redirect window it positions itself. Create instances with createPopupWindow().
class PopupWindow {
public:
  using ConfigureCallback = std::function<void(std::uint32_t width, std::uint32_t height)>;
  using PrepareFrameCallback = std::function<void(bool needsUpdate, bool needsLayout)>;
  using UpdateCallback = std::function<void()>;
  using FrameTickCallback = std::function<void(float deltaMs)>;
  using ScaleChangedCallback = std::function<void(float scale)>;

  virtual ~PopupWindow() = default;

  // Parent named by attachToParent (a layer surface, see LayerSurfacePopupAttach) or by a parent popup's
  // xdgSurface(). The configure callback runs before these return.
  virtual bool initialize(const PopupParentAttach& attachToParent, wl_output* output, PopupSurfaceConfig config) = 0;
  virtual bool initializeAsChild(xdg_surface* parentXdgSurface, wl_output* output, PopupSurfaceConfig config) = 0;
  virtual bool resize(std::uint32_t width, std::uint32_t height, bool commit = true) = 0;
  virtual bool repositionAnchor(const PopupSurfaceConfig& anchorConfig, bool commit = true) = 0;
  // Called once when the popup is dismissed from outside (click outside a grabbing popup).
  virtual void setDismissedCallback(std::function<void()> callback) = 0;
  // Parent identity for child popups (on X11 an opaque key, never a Wayland object).
  [[nodiscard]] virtual xdg_surface* xdgSurface() const noexcept = 0;
  // Position relative to the parent surface.
  [[nodiscard]] virtual std::int32_t configuredX() const noexcept = 0;
  [[nodiscard]] virtual std::int32_t configuredY() const noexcept = 0;

  [[nodiscard]] virtual bool isRunning() const noexcept = 0;
  virtual void setConfigureCallback(ConfigureCallback callback) = 0;
  virtual void setPrepareFrameCallback(PrepareFrameCallback callback) = 0;
  virtual void setUpdateCallback(UpdateCallback callback) = 0;
  virtual void setFrameTickCallback(FrameTickCallback callback) = 0;
  virtual void setScaleChangedCallback(ScaleChangedCallback callback) = 0;
  virtual void setAnimationManager(AnimationManager* manager) noexcept = 0;
  virtual void setSceneRoot(Node* root) = 0;
  virtual void setRenderContext(RenderContext* context) = 0;
  virtual void setOverlayNode(Node* node) = 0;
  [[nodiscard]] virtual RenderContext* renderContext() const noexcept = 0;
  [[nodiscard]] virtual RenderTarget& renderTarget() noexcept = 0;
  // Identity for input routing (on X11 an opaque key).
  [[nodiscard]] virtual wl_surface* wlSurface() const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t width() const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t height() const noexcept = 0;
  virtual void setInputRegion(const std::vector<InputRect>& rects) = 0;
  virtual void requestUpdate() = 0;
  virtual void requestUpdateOnly() = 0;
  virtual void requestLayout() = 0;
  virtual void requestRedraw() = 0;
  virtual void requestFrameTick() = 0;
  virtual void renderNow() = 0;
};

// A PopupSurface when `connection` is connected to a compositor, otherwise the popup made by the installed foreign
// factory (X11).
std::unique_ptr<PopupWindow> createPopupWindow(WaylandConnection& connection);

using ForeignPopupWindowFactory = std::function<std::unique_ptr<PopupWindow>()>;
// Installed by a foreign display backend for its lifetime; pass {} to remove it.
void setForeignPopupWindowFactory(ForeignPopupWindowFactory factory);
