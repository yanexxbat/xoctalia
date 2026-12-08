#include "x11/x11_capture.h"

#include "x11/x11_connection.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

namespace {

  template <typename T> struct FreeDeleter {
    void operator()(T* p) const noexcept { std::free(p); }
  };
  template <typename T> using Reply = std::unique_ptr<T, FreeDeleter<T>>;

  struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
  };

  Rect intersect(const Rect& a, const Rect& b) {
    const int x0 = std::max(a.x, b.x);
    const int y0 = std::max(a.y, b.y);
    const int x1 = std::min(a.x + a.width, b.x + b.width);
    const int y1 = std::min(a.y + a.height, b.y + b.height);
    return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
  }

  struct Candidate {
    xcb_window_t window = XCB_WINDOW_NONE;
    Rect content; // root coordinates of the window's inside (border excluded)
    std::uint8_t depth = 0;
  };

  inline std::uint8_t mulDiv255(unsigned value, unsigned factor) {
    const unsigned t = value * factor + 128U;
    return static_cast<std::uint8_t>((t + (t >> 8U)) >> 8U);
  }

  // Composes `src` (32 bpp ZPixmap, little-endian B, G, R, A/X) over the canvas at canvas position (dx, dy).
  void compose(
      X11CaptureImage& canvas, const std::uint8_t* src, int srcWidth, int srcHeight, int srcStride, int dx, int dy,
      bool hasAlpha
  ) {
    for (int row = 0; row < srcHeight; ++row) {
      const std::uint8_t* in = src + static_cast<std::size_t>(row) * static_cast<std::size_t>(srcStride);
      std::uint8_t* out = canvas.rgba.data()
          + ((static_cast<std::size_t>(dy + row) * static_cast<std::size_t>(canvas.width)) + static_cast<std::size_t>(dx))
              * 4U;
      for (int col = 0; col < srcWidth; ++col, in += 4, out += 4) {
        if (!hasAlpha || in[3] == 255) {
          out[0] = in[2];
          out[1] = in[1];
          out[2] = in[0];
        } else if (in[3] != 0) {
          const unsigned inverse = 255U - in[3];
          out[0] = static_cast<std::uint8_t>(std::min(255U, in[2] + static_cast<unsigned>(mulDiv255(out[0], inverse))));
          out[1] = static_cast<std::uint8_t>(std::min(255U, in[1] + static_cast<unsigned>(mulDiv255(out[1], inverse))));
          out[2] = static_cast<std::uint8_t>(std::min(255U, in[0] + static_cast<unsigned>(mulDiv255(out[2], inverse))));
        }
      }
    }
  }

  // GetImage replies are limited by the request length only in the request direction, but a single huge reply still
  // has to fit in memory twice; read tall windows in bands.
  constexpr int kBandPixels = 2048 * 1024;

  void captureWindow(xcb_connection_t* conn, const Candidate& candidate, const Rect& target, X11CaptureImage& canvas) {
    const Rect visible = intersect(candidate.content, target);
    if (visible.width <= 0 || visible.height <= 0) {
      return;
    }
    const int bandRows = std::max(1, kBandPixels / visible.width);
    for (int band = 0; band < visible.height; band += bandRows) {
      const int rows = std::min(bandRows, visible.height - band);
      Reply<xcb_get_image_reply_t> image(xcb_get_image_reply(
          conn,
          xcb_get_image(
              conn, XCB_IMAGE_FORMAT_Z_PIXMAP, candidate.window,
              static_cast<std::int16_t>(visible.x - candidate.content.x),
              static_cast<std::int16_t>(visible.y - candidate.content.y + band), static_cast<std::uint16_t>(visible.width),
              static_cast<std::uint16_t>(rows), ~0U
          ),
          nullptr
      ));
      if (image == nullptr) {
        return; // unmapped meanwhile, or not readable (BadMatch): skip it
      }
      const int length = xcb_get_image_data_length(image.get());
      const int stride = rows > 0 ? length / rows : 0;
      if (stride < visible.width * 4) {
        return; // not 32 bits per pixel (depth 15/16 visuals): not handled
      }
      compose(
          canvas, xcb_get_image_data(image.get()), visible.width, rows, stride, visible.x - target.x,
          visible.y - target.y + band, candidate.depth == 32
      );
    }
  }

  void overlayCursor(xcb_connection_t* conn, const Rect& target, X11CaptureImage& canvas) {
    Reply<xcb_xfixes_get_cursor_image_reply_t> cursor(
        xcb_xfixes_get_cursor_image_reply(conn, xcb_xfixes_get_cursor_image(conn), nullptr)
    );
    if (cursor == nullptr || cursor->width == 0 || cursor->height == 0) {
      return;
    }
    const std::uint32_t* pixels = xcb_xfixes_get_cursor_image_cursor_image(cursor.get());
    const int originX = cursor->x - cursor->xhot - target.x;
    const int originY = cursor->y - cursor->yhot - target.y;
    for (int row = 0; row < cursor->height; ++row) {
      const int y = originY + row;
      if (y < 0 || y >= canvas.height) {
        continue;
      }
      for (int col = 0; col < cursor->width; ++col) {
        const int x = originX + col;
        if (x < 0 || x >= canvas.width) {
          continue;
        }
        // XFixes cursor images are premultiplied ARGB.
        const std::uint32_t argb = pixels[(row * cursor->width) + col];
        const unsigned a = argb >> 24U;
        if (a == 0) {
          continue;
        }
        std::uint8_t* out = canvas.rgba.data() + ((static_cast<std::size_t>(y) * canvas.width) + x) * 4U;
        const unsigned inverse = 255U - a;
        out[0] = static_cast<std::uint8_t>(std::min(255U, ((argb >> 16U) & 0xFFU) + mulDiv255(out[0], inverse)));
        out[1] = static_cast<std::uint8_t>(std::min(255U, ((argb >> 8U) & 0xFFU) + mulDiv255(out[1], inverse)));
        out[2] = static_cast<std::uint8_t>(std::min(255U, (argb & 0xFFU) + mulDiv255(out[2], inverse)));
      }
    }
  }

} // namespace

std::optional<X11CaptureImage>
captureScreenRect(X11Connection& connection, int x, int y, int width, int height, bool includeCursor, std::string& error) {
  xcb_connection_t* conn = connection.xcb();
  if (conn == nullptr || width <= 0 || height <= 0) {
    error = "no X connection or empty capture rectangle";
    return std::nullopt;
  }
  const Rect screen{0, 0, static_cast<int>(connection.screenWidth()), static_cast<int>(connection.screenHeight())};
  const Rect target{x, y, width, height};

  Reply<xcb_query_tree_reply_t> tree(xcb_query_tree_reply(conn, xcb_query_tree(conn, connection.root()), nullptr));
  if (tree == nullptr) {
    error = "QueryTree on the root window failed";
    return std::nullopt;
  }
  const xcb_window_t* children = xcb_query_tree_children(tree.get());
  const int count = xcb_query_tree_children_length(tree.get());

  // Ask for every window's attributes and geometry at once, then read the replies.
  std::vector<xcb_get_window_attributes_cookie_t> attributeCookies;
  std::vector<xcb_get_geometry_cookie_t> geometryCookies;
  attributeCookies.reserve(static_cast<std::size_t>(count));
  geometryCookies.reserve(static_cast<std::size_t>(count));
  for (int i = 0; i < count; ++i) {
    attributeCookies.push_back(xcb_get_window_attributes(conn, children[i]));
    geometryCookies.push_back(xcb_get_geometry(conn, children[i]));
  }
  std::vector<Candidate> candidates;
  for (int i = 0; i < count; ++i) {
    Reply<xcb_get_window_attributes_reply_t> attributes(
        xcb_get_window_attributes_reply(conn, attributeCookies[static_cast<std::size_t>(i)], nullptr)
    );
    Reply<xcb_get_geometry_reply_t> geometry(
        xcb_get_geometry_reply(conn, geometryCookies[static_cast<std::size_t>(i)], nullptr)
    );
    if (attributes == nullptr || geometry == nullptr) {
      continue;
    }
    if (attributes->map_state != XCB_MAP_STATE_VIEWABLE || attributes->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT) {
      continue;
    }
    if (geometry->depth != 24 && geometry->depth != 32) {
      continue;
    }
    Rect content{
        geometry->x + geometry->border_width, geometry->y + geometry->border_width, geometry->width, geometry->height
    };
    // Unredirected windows can only be read where they are on screen.
    if (!connection.compositingManagerRunning()) {
      content = intersect(content, screen);
    }
    if (intersect(content, target).width <= 0 || intersect(content, target).height <= 0) {
      continue;
    }
    candidates.push_back({children[i], content, geometry->depth});
  }

  X11CaptureImage canvas;
  canvas.width = width;
  canvas.height = height;
  canvas.rgba.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U, 0);
  for (std::size_t i = 3; i < canvas.rgba.size(); i += 4) {
    canvas.rgba[i] = 255;
  }
  for (const Candidate& candidate : candidates) {
    captureWindow(conn, candidate, target, canvas);
  }
  if (includeCursor && connection.extensions().xfixes) {
    overlayCursor(conn, target, canvas);
  }
  return canvas;
}

std::optional<X11CaptureImage> captureWindowContents(X11Connection& connection, std::uint32_t window, std::string& error) {
  xcb_connection_t* conn = connection.xcb();
  if (conn == nullptr || window == XCB_WINDOW_NONE) {
    error = "no X connection or window";
    return std::nullopt;
  }
  const auto attributesCookie = xcb_get_window_attributes(conn, window);
  const auto geometryCookie = xcb_get_geometry(conn, window);
  Reply<xcb_get_window_attributes_reply_t> attributes(xcb_get_window_attributes_reply(conn, attributesCookie, nullptr));
  Reply<xcb_get_geometry_reply_t> geometry(xcb_get_geometry_reply(conn, geometryCookie, nullptr));
  if (attributes == nullptr || geometry == nullptr) {
    error = "window is gone";
    return std::nullopt;
  }
  if (attributes->map_state != XCB_MAP_STATE_VIEWABLE) {
    error = "window is not viewable";
    return std::nullopt;
  }
  if (geometry->depth != 24 && geometry->depth != 32) {
    error = "unsupported window depth";
    return std::nullopt;
  }
  const Rect content{0, 0, geometry->width, geometry->height};
  if (content.width <= 0 || content.height <= 0) {
    error = "empty window";
    return std::nullopt;
  }
  X11CaptureImage canvas;
  canvas.width = content.width;
  canvas.height = content.height;
  canvas.rgba.assign(static_cast<std::size_t>(canvas.width) * static_cast<std::size_t>(canvas.height) * 4U, 0);
  for (std::size_t i = 3; i < canvas.rgba.size(); i += 4) {
    canvas.rgba[i] = 255;
  }
  // Candidate coordinates relative to the window itself: GetImage offsets are content.x/y-relative.
  captureWindow(conn, Candidate{window, content, geometry->depth}, content, canvas);
  return canvas;
}
