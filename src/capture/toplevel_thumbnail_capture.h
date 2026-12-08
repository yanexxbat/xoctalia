#pragma once

#include "capture/screencopy_capture.h"
#include "core/timer_manager.h"
#include "shell/wayland/capture_globals.h"

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

class ImageCaptureGlobals;
class WaylandConnection;
struct ToplevelThumbnailCapturePending;
struct ext_foreign_toplevel_handle_v1;

namespace capture {
  std::optional<ScreencopyImage> makeToplevelThumbnail(
      std::span<const std::uint8_t> pixels, int width, int height, std::uint32_t format, int maxWidth, int maxHeight,
      std::int32_t transform
  );
}

// One-shot snapshots from an ext-foreign-toplevel handle: positive bounds downscale; zero bounds keep native size.
class ToplevelThumbnailCapture {
public:
  using CompletionCallback = std::function<void(std::optional<ScreencopyImage>, std::string error)>;

  explicit ToplevelThumbnailCapture(WaylandConnection& wayland);
  ~ToplevelThumbnailCapture();

  bool available() const noexcept;
  bool busy() const noexcept { return m_pending != nullptr || m_foreignResult != nullptr; }
  void capture(ext_foreign_toplevel_handle_v1* handle, int maxWidth, int maxHeight, CompletionCallback onComplete);
  void cancelInFlight();

private:
  friend struct ToplevelThumbnailCapturePending;
  struct ForeignResult {
    std::optional<ScreencopyImage> image;
    std::string error;
  };
  void captureForeign(
      const ImageCaptureGlobals::ForeignToplevelCapture& foreign, ext_foreign_toplevel_handle_v1* handle, int maxWidth,
      int maxHeight, CompletionCallback onComplete
  );
  void fail(std::string message);
  void finish(ScreencopyImage image);

  WaylandConnection& m_wayland;
  ImageCaptureGlobals& m_imageCapture;
  std::unique_ptr<ToplevelThumbnailCapturePending> m_pending;
  CompletionCallback m_onComplete;
  std::shared_ptr<ForeignResult> m_foreignResult;
  Timer m_timeout;
};
