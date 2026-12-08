#pragma once

#include "capture/screencopy_capture.h"
#include "wayland/wayland_extension.h"

#include <functional>
#include <optional>
#include <string>

class WaylandConnection;
struct ext_foreign_toplevel_handle_v1;
struct ext_foreign_toplevel_image_capture_source_manager_v1;
struct ext_image_copy_capture_manager_v1;
struct ext_output_image_capture_source_manager_v1;
struct zwlr_screencopy_manager_v1;

// wlr-screencopy output capture. Separate from ImageCaptureGlobals so a sibling capture connection binds only this.
class ScreencopyGlobals final : public WaylandExtension {
public:
  explicit ScreencopyGlobals(WaylandConnection& connection);

  void onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) override;
  void releaseGlobals() override;

  zwlr_screencopy_manager_v1* manager() const noexcept { return m_manager; }

  // Output capture without wlr-screencopy, from a foreign display backend (X11). Synchronous: returns the image or
  // nullopt with `error` set. Region is in output-logical coordinates, like capture_output_region.
  using ForeignCapture = std::function<std::optional<ScreencopyImage>(
      wl_output* output, std::optional<LogicalRect> region, bool overlayCursor, std::string& error
  )>;
  void setForeignCapture(ForeignCapture capture) { m_foreignCapture = std::move(capture); }
  [[nodiscard]] const ForeignCapture& foreignCapture() const noexcept { return m_foreignCapture; }
  // True when outputs can be captured at all: wlr-screencopy or a foreign capture.
  [[nodiscard]] bool captureAvailable() const noexcept { return m_manager != nullptr || m_foreignCapture != nullptr; }

private:
  zwlr_screencopy_manager_v1* m_manager = nullptr;
  ForeignCapture m_foreignCapture;
};

// ext-image-copy-capture with its output and foreign-toplevel capture sources.
class ImageCaptureGlobals final : public WaylandExtension {
public:
  explicit ImageCaptureGlobals(WaylandConnection& connection);

  void onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) override;
  void releaseGlobals() override;

  ext_image_copy_capture_manager_v1* copyCaptureManager() const noexcept { return m_copyCaptureManager; }
  ext_output_image_capture_source_manager_v1* outputSourceManager() const noexcept { return m_outputSourceManager; }
  ext_foreign_toplevel_image_capture_source_manager_v1* foreignToplevelSourceManager() const noexcept {
    return m_foreignToplevelSourceManager;
  }

  // Window capture without ext-image-copy-capture, from a foreign display backend (X11). Synchronous, native size.
  // The handle is the identity the backend put into ToplevelInfo::extHandle.
  using ForeignToplevelCapture =
      std::function<std::optional<ScreencopyImage>(ext_foreign_toplevel_handle_v1* handle, std::string& error)>;
  void setForeignToplevelCapture(ForeignToplevelCapture capture) { m_foreignToplevelCapture = std::move(capture); }
  [[nodiscard]] const ForeignToplevelCapture& foreignToplevelCapture() const noexcept {
    return m_foreignToplevelCapture;
  }

private:
  ForeignToplevelCapture m_foreignToplevelCapture;
  ext_image_copy_capture_manager_v1* m_copyCaptureManager = nullptr;
  ext_output_image_capture_source_manager_v1* m_outputSourceManager = nullptr;
  ext_foreign_toplevel_image_capture_source_manager_v1* m_foreignToplevelSourceManager = nullptr;
};
