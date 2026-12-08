#pragma once

#include "core/input/input_rect.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class AnimationManager;
class Node;
class RenderContext;
class RenderTarget;
class WaylandConnection;
struct wl_output;
struct wl_surface;
struct zwlr_layer_surface_v1;

// Layer-shell vocabulary, shared by the Wayland LayerSurface and the X11 backend's equivalent.
enum class LayerShellLayer : std::uint32_t {
  Background = 0,
  Bottom = 1,
  Top = 2,
  Overlay = 3,
};

enum class LayerShellKeyboard : std::uint32_t {
  None = 0,
  Exclusive = 1,
  OnDemand = 2,
};

LayerShellLayer layerShellLayerFromConfig(std::string_view layer);

namespace LayerShellAnchor {
  inline constexpr std::uint32_t Top = 1;
  inline constexpr std::uint32_t Bottom = 2;
  inline constexpr std::uint32_t Left = 4;
  inline constexpr std::uint32_t Right = 8;
} // namespace LayerShellAnchor

struct LayerSurfaceConfig {
  std::string nameSpace = "noctalia";
  LayerShellLayer layer = LayerShellLayer::Top;
  std::uint32_t anchor = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::int32_t exclusiveZone = 0;
  std::int32_t marginTop = 0;
  std::int32_t marginRight = 0;
  std::int32_t marginBottom = 0;
  std::int32_t marginLeft = 0;
  LayerShellKeyboard keyboard = LayerShellKeyboard::None;
  std::uint32_t defaultWidth = 1920;
  std::uint32_t defaultHeight = 0;
  bool prewarmBlur = false;
};

// What shell components need from a per-output layer surface, independent of the windowing system: the Surface frame
// contract (PrepareFrame -> Update -> Layout -> Render) plus layer-shell placement. LayerSurface implements it on
// zwlr_layer_shell_v1; X11LayerSurface implements it with an X11 window. Create instances with
// createShellLayerSurface() so the active backend picks the implementation.
class ShellLayerSurface {
public:
  using ConfigureCallback = std::function<void(std::uint32_t width, std::uint32_t height)>;
  using PrepareFrameCallback = std::function<void(bool needsUpdate, bool needsLayout)>;
  using UpdateCallback = std::function<void()>;
  using FrameTickCallback = std::function<void(float deltaMs)>;
  using FirstFrameGate = std::function<bool()>;

  virtual ~ShellLayerSurface() = default;

  virtual bool initialize(wl_output* output) = 0;
  [[nodiscard]] virtual bool isRunning() const noexcept = 0;

  virtual void setConfigureCallback(ConfigureCallback callback) = 0;
  virtual void setPrepareFrameCallback(PrepareFrameCallback callback) = 0;
  virtual void setUpdateCallback(UpdateCallback callback) = 0;
  virtual void setFrameTickCallback(FrameTickCallback callback) = 0;
  virtual void setClosedCallback(std::function<void()> callback) = 0;
  virtual void holdFirstFrameUntil(FirstFrameGate gate) = 0;

  virtual void setAnimationManager(AnimationManager* manager) noexcept = 0;
  virtual void setSceneRoot(Node* root) = 0;
  virtual void setRenderContext(RenderContext* context) = 0;
  virtual void setOverlayNode(Node* node) = 0;
  [[nodiscard]] virtual RenderContext* renderContext() const noexcept = 0;
  [[nodiscard]] virtual RenderTarget& renderTarget() noexcept = 0;

  virtual void requestUpdate() = 0;
  virtual void requestUpdateOnly() = 0;
  virtual void requestLayout() = 0;
  virtual void requestRedraw() = 0;
  virtual void requestFrameTick() = 0;
  virtual void renderNow() = 0;
  virtual void discardPendingFrameCallback() = 0;
  // Runs after each presented frame, like a wl_surface frame callback. Only foreign backends call it; the lock screen
  // uses it there to pace its transitions and to know when a lock frame is on screen.
  virtual void setFrameDoneCallback(std::function<void()> /*callback*/) {}

  // Identity of the surface for input routing and output bookkeeping. On X11 it is an opaque key, never a Wayland
  // object (see ForeignDisplaySource).
  [[nodiscard]] virtual wl_surface* wlSurface() const noexcept = 0;
  // The zwlr_layer_surface_v1 for xdg popups parented to this surface; nullptr where there is none (X11).
  [[nodiscard]] virtual zwlr_layer_surface_v1* layerSurface() const noexcept = 0;
  // Logical size.
  [[nodiscard]] virtual std::uint32_t width() const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t height() const noexcept = 0;
  // Device pixels per logical pixel, and logical -> buffer sizes.
  [[nodiscard]] virtual float effectiveBufferScale() const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t bufferWidthFor(std::uint32_t logicalWidth) const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t bufferHeightFor(std::uint32_t logicalHeight) const noexcept = 0;

  virtual void setInputRegion(const std::vector<InputRect>& rects) = 0;
  virtual void setOpaque(bool opaque) = 0;

  virtual void requestSize(std::uint32_t width, std::uint32_t height) = 0;
  virtual void setAnchorAndSize(std::uint32_t anchor, std::uint32_t width, std::uint32_t height) = 0;
  virtual void setLayer(LayerShellLayer layer) = 0;
  virtual void setMargins(std::int32_t top, std::int32_t right, std::int32_t bottom, std::int32_t left) = 0;
  virtual void setExclusiveZone(std::int32_t exclusiveZone) = 0;
  virtual void setClickThrough(bool clickThrough) = 0;
  virtual void setKeyboardInteractivity(LayerShellKeyboard mode) = 0;
  virtual void setBlurRegion(const std::vector<InputRect>& rects) = 0;
  virtual void releaseBlurEffect() = 0;

  [[nodiscard]] virtual LayerShellKeyboard keyboardInteractivity() const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t anchor() const noexcept = 0;
  [[nodiscard]] virtual std::int32_t marginTop() const noexcept = 0;
  [[nodiscard]] virtual std::int32_t marginRight() const noexcept = 0;
  [[nodiscard]] virtual std::int32_t marginBottom() const noexcept = 0;
  [[nodiscard]] virtual std::int32_t marginLeft() const noexcept = 0;
};

// Creates the layer surface for the active display backend: a LayerSurface when `wayland` is connected to a
// compositor, otherwise the surface made by the installed foreign factory (X11). Returns nullptr when neither exists.
std::unique_ptr<ShellLayerSurface> createShellLayerSurface(WaylandConnection& wayland, LayerSurfaceConfig config);

using ForeignLayerSurfaceFactory = std::function<std::unique_ptr<ShellLayerSurface>(LayerSurfaceConfig config)>;
// Installed by a foreign display backend for its lifetime; pass {} to remove it.
void setForeignLayerSurfaceFactory(ForeignLayerSurfaceFactory factory);
