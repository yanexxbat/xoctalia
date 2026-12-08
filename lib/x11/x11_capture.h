#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

class X11Connection;

struct X11CaptureImage {
  int width = 0;
  int height = 0;
  std::vector<std::uint8_t> rgba; // R, G, B, A per pixel, rows top to bottom, opaque
};

// Captures a rectangle of the screen (root coordinates, pixels).
//
// Reading the root window is not enough under a compositing manager: windows are redirected offscreen and the
// compositor presents them itself (with GL on NVIDIA the root contents can be minutes old). This instead reads every
// viewable top-level window from its own contents, which redirection keeps current, and composes them bottom to top
// (ARGB windows blended, premultiplied). The compositor's own effects (shadows, blur, rounded corners, fades) are not
// in the result. Without a compositing manager the same works on the plain framebuffer.
[[nodiscard]] std::optional<X11CaptureImage>
captureScreenRect(X11Connection& connection, int x, int y, int width, int height, bool includeCursor, std::string& error);

// Captures one window's own contents (its inside, border excluded), composed over black. Under a compositing manager
// this is current even where other windows cover it; without one, covered parts show whatever is on top. Fails for
// windows that are not viewable (unmapped, on another workspace of a WM that unmaps them).
std::optional<X11CaptureImage> captureWindowContents(X11Connection& connection, std::uint32_t window, std::string& error);
