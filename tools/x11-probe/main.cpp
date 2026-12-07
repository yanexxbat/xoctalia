// noctalia-x11-probe: exercises the X11 backend (lib/x11) and the shared renderer on a real X server.
//
//   noctalia-x11-probe [--probe]              print extensions, compositor, WM, monitors, EGL config, VXWM state
//   noctalia-x11-probe --demo [SECONDS]       a Noctalia-rendered bar on every monitor (default 10 s)
//                       [--no-strut]          don't reserve screen space for the demo bars
//                       [--keyboard]          bars take keyboard focus on click (X11Keyboard::OnDemand)
//                       [--seconds]           clock with seconds (redraws every second; default HH:MM = idle bar)
//                       [--position top|bottom]
//
// Not a shell: it is the Phase 2 test harness for windows, rendering, input, monitors and window manager state.

#include "core/application_identity.h"
#include "core/deferred_call.h"
#include "core/files/resource_paths.h"
#include "core/log.h"
#include "core/timer_manager.h"
#include "core/ui_phase.h"
#include "render/animation/animation_manager.h"
#include "render/core/async_texture_cache.h"
#include "render/gl_shared_context.h"
#include "render/render_context.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/flex.h"
#include "ui/controls/glyph.h"
#include "ui/controls/label.h"
#include "ui/palette.h"
#include "x11/x11_connection.h"
#include "x11/x11_surface.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <memory>
#include <poll.h>
#include <print>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <unistd.h>
#include <vector>
#include <xcb/composite.h>

#ifndef NOCTALIA_SOURCE_ROOT
#define NOCTALIA_SOURCE_ROOT "."
#endif

namespace {

  constexpr Logger kLog("x11-probe");

  // ── Window manager state (EWMH + VXWM root properties) ────────────────────

  struct MonitorTags {
    bool known = false;
    std::uint32_t selected = 0;
    std::uint32_t occupied = 0;
    std::uint32_t urgent = 0;
    bool focused = false;
  };

  // VXWM builds with the local state patch export "_VXWM_MON_<x>_<y>" = "<sel> <occ> <urg> <float> <cx> <cy>
  // <focused>".
  MonitorTags readVxwmMonitor(X11Connection& x11, const X11Monitor& monitor) {
    MonitorTags tags;
    const auto value =
        x11.getStringProperty(x11.root(), x11.atom(std::format("_VXWM_MON_{}_{}", monitor.x, monitor.y)));
    if (!value.has_value()) {
      return tags;
    }
    unsigned sel = 0;
    unsigned occ = 0;
    unsigned urg = 0;
    int floating = 0;
    int cx = 0;
    int cy = 0;
    int focused = 0;
    if (std::sscanf(value->c_str(), "%u %u %u %d %d %d %d", &sel, &occ, &urg, &floating, &cx, &cy, &focused) >= 3) {
      tags = {.known = true, .selected = sel, .occupied = occ, .urgent = urg, .focused = focused != 0};
    }
    return tags;
  }

  std::string describeTags(X11Connection& x11, const X11Monitor& monitor) {
    const auto names = x11.getStringListProperty(x11.root(), x11.atom("_NET_DESKTOP_NAMES"));
    const MonitorTags tags = readVxwmMonitor(x11, monitor);
    if (!tags.known) {
      const auto current = x11.getCardinalProperty(x11.root(), x11.atom("_NET_CURRENT_DESKTOP"));
      if (current.empty()) {
        return "no workspace info";
      }
      const std::uint32_t index = current.front();
      return std::format("desktop {}", index < names.size() ? names[index] : std::to_string(index + 1));
    }
    std::string out;
    for (std::uint32_t i = 0; i < 32; ++i) {
      const std::uint32_t bit = 1U << i;
      if ((tags.selected & bit) == 0 && (tags.occupied & bit) == 0 && (tags.urgent & bit) == 0) {
        continue;
      }
      const std::string name = i < names.size() ? names[i] : std::to_string(i + 1);
      if (!out.empty()) {
        out += "  ";
      }
      if ((tags.selected & bit) != 0) {
        out += "[" + name + "]";
      } else if ((tags.urgent & bit) != 0) {
        out += "!" + name;
      } else {
        out += name;
      }
    }
    return out.empty() ? "-" : out;
  }

  std::string activeWindowTitle(X11Connection& x11) {
    const auto active = x11.getCardinalProperty(x11.root(), x11.atom("_NET_ACTIVE_WINDOW"), XCB_ATOM_WINDOW);
    if (active.empty() || active.front() == 0) {
      return {};
    }
    auto title = x11.getStringProperty(active.front(), x11.atom("_NET_WM_NAME"));
    if (!title.has_value()) {
      title = x11.getStringProperty(active.front(), XCB_ATOM_WM_NAME);
    }
    return title.value_or("");
  }

  // ── Resource usage ─────────────────────────────────────────────────────────

  long rssKiB() {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (f == nullptr) {
      return -1;
    }
    char line[256];
    long value = -1;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
      if (std::sscanf(line, "VmRSS: %ld kB", &value) == 1) {
        break;
      }
    }
    std::fclose(f);
    return value;
  }

  double cpuSeconds() {
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec)
        + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
  }

  // ── Demo bar ───────────────────────────────────────────────────────────────

  struct Bar {
    std::uint32_t monitorId = 0;
    std::string monitorName;
    std::unique_ptr<X11Surface> surface;
    std::unique_ptr<Node> root;
    InputDispatcher input;
    AnimationManager animations;
    Label* clock = nullptr;
    Label* tags = nullptr;
    Label* title = nullptr;
    Label* info = nullptr;
    std::uint64_t frames = 0;
  };

  class Demo {
  public:
    Demo(X11Connection& x11, RenderContext& render, bool strut, bool bottom, bool seconds, bool keyboard)
        : m_x11(x11), m_render(render), m_strut(strut), m_bottom(bottom), m_seconds(seconds), m_keyboard(keyboard) {}

    void start() {
      for (const auto& monitor : m_x11.monitors()) {
        addBar(monitor);
      }
      m_x11.setMonitorsChangedCallback([this] { syncMonitors(); });
      m_rootListener = m_x11.addRootPropertyListener([this](xcb_window_t /*window*/, xcb_atom_t atom) {
        const std::string name = m_x11.atomName(atom);
        if (name.starts_with("_VXWM_MON_")
            || name == "_NET_CURRENT_DESKTOP"
            || name == "_NET_ACTIVE_WINDOW"
            || name == "_NET_DESKTOP_NAMES") {
          ++m_wmEvents;
          refreshWmState();
        }
      });
      scheduleClock();
    }

    void stop() {
      m_clockTimer.stop();
      m_x11.removeRootPropertyListener(m_rootListener);
      m_bars.clear();
      m_x11.flush();
    }

    [[nodiscard]] bool quitRequested() const noexcept { return m_quit; }
    [[nodiscard]] std::uint64_t wmEvents() const noexcept { return m_wmEvents; }
    [[nodiscard]] const std::vector<std::unique_ptr<Bar>>& bars() const noexcept { return m_bars; }

  private:
    void addBar(const X11Monitor& monitor) {
      constexpr std::uint32_t kHeight = 40;
      constexpr std::int32_t kMargin = 8;
      auto bar = std::make_unique<Bar>();
      bar->monitorId = monitor.id;
      bar->monitorName = monitor.name;
      bar->surface = std::make_unique<X11Surface>(
          m_x11,
          X11SurfaceConfig{
              .role = X11SurfaceRole::Dock,
              .name = "noctalia-bar",
              .wmClass = "noctalia",
              .anchor = (m_bottom ? X11Anchor::Bottom : X11Anchor::Top) | X11Anchor::Left | X11Anchor::Right,
              .height = kHeight,
              .exclusiveZone = m_strut ? static_cast<std::int32_t>(kHeight) : 0,
              .marginTop = m_bottom ? 0 : kMargin,
              .marginRight = kMargin,
              .marginBottom = m_bottom ? kMargin : 0,
              .marginLeft = kMargin,
              .keyboard = m_keyboard ? X11Keyboard::OnDemand : X11Keyboard::None,
          }
      );
      Bar* raw = bar.get();
      X11Surface& surface = *raw->surface;
      surface.setRenderContext(&m_render);
      surface.setAnimationManager(&raw->animations);
      surface.setPrepareFrameCallback([this, raw](bool /*needsUpdate*/, bool needsLayout) {
        prepare(*raw, needsLayout);
      });
      surface.setPointerEventCallback([this, raw](const PointerEvent& event) { onPointer(*raw, event); });
      surface.setKeyboardEventCallback([raw](const KeyboardEvent& event) {
        if (std::getenv("NOCTALIA_X11_PROBE_TRACE") != nullptr) {
          std::println(
              "key {} sym=0x{:x} utf32=0x{:x} mods=0x{:x} pressed={} repeat={}", raw->monitorName, event.sym,
              event.utf32, event.modifiers, event.pressed, event.repeat
          );
        }
        raw->input.keyEvent(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
      });
      surface.setFocusCallback([raw](bool focused) {
        if (std::getenv("NOCTALIA_X11_PROBE_TRACE") != nullptr) {
          std::println("focus {} {}", raw->monitorName, focused ? "in" : "out");
        }
      });
      surface.setClosedCallback([this, id = monitor.id] {
        DeferredCall::callLater([this, id] {
          std::erase_if(m_bars, [id](const auto& b) { return b->monitorId == id; });
        });
      });
      raw->input.setCursorShapeCallback([raw](std::uint32_t /*serial*/, std::uint32_t shape) {
        raw->surface->setCursorShape(shape);
      });
      if (!surface.initialize(monitor.id)) {
        kLog.warn("bar on {} failed to initialize", monitor.name);
        return;
      }
      m_bars.push_back(std::move(bar));
    }

    void syncMonitors() {
      std::erase_if(m_bars, [this](const auto& bar) { return m_x11.findMonitor(bar->monitorId) == nullptr; });
      for (auto& bar : m_bars) {
        bar->surface->syncMonitor();
      }
      for (const auto& monitor : m_x11.monitors()) {
        if (std::ranges::none_of(m_bars, [&](const auto& b) { return b->monitorId == monitor.id; })) {
          addBar(monitor);
        }
      }
    }

    void prepare(Bar& bar, bool needsLayout) {
      X11Surface& surface = *bar.surface;
      const auto w = static_cast<float>(surface.width());
      const auto h = static_cast<float>(surface.height());
      m_render.makeCurrent(surface.renderTarget());
      Renderer& renderer = surface.renderTarget().renderer();

      if (bar.root == nullptr || bar.root->width() != w || bar.root->height() != h) {
        UiPhaseScope layoutPhase(UiPhase::Layout);
        buildScene(bar, w, h);
        needsLayout = true;
      }
      if (needsLayout) {
        UiPhaseScope layoutPhase(UiPhase::Layout);
        bar.root->layout(renderer);
      }
    }

    void buildScene(Bar& bar, float w, float h) {
      bar.root = ui::node({.width = w, .height = h});
      bar.root->addChild(
          ui::box({
              .fill = colorSpecFromRole(ColorRole::Surface, 0.82F),
              .border = colorSpecFromRole(ColorRole::OutlineVariant, 0.6F),
              .borderWidth = 1.0F,
              .radius = h / 2.0F,
              .width = w,
              .height = h,
          })
      );

      auto row = ui::row(
          ui::FlexProps{
              .align = FlexAlign::Center,
              .gap = 12.0F,
              .paddingH = 16.0F,
              .width = w,
              .height = h,
          },
          ui::glyph({.glyph = "layout-grid", .glyphSize = 18.0F, .color = colorSpecFromRole(ColorRole::Primary)}),
          ui::label({
              .out = &bar.tags,
              .text = describeTags(m_x11, *m_x11.findMonitor(bar.monitorId)),
              .fontSize = 14.0F,
              .fontWeight = FontWeight::Bold,
              .color = colorSpecFromRole(ColorRole::OnSurface),
          }),
          ui::label({
              .out = &bar.title,
              .text = activeWindowTitle(m_x11),
              .fontSize = 13.0F,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .maxLines = 1,
              .ellipsize = TextEllipsize::End,
              .flexGrow = 1.0F,
          }),
          ui::label({
              .out = &bar.info,
              .text = std::format("X11 · {} · {:.0f} Hz", bar.monitorName, refreshHz(bar)),
              .fontSize = 12.0F,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          }),
          ui::label({
              .out = &bar.clock,
              .text = clockText(),
              .fontSize = 14.0F,
              .fontWeight = FontWeight::Bold,
              .color = colorSpecFromRole(ColorRole::Primary),
          }),
          ui::button({
              .text = "Quit",
              .glyph = "x",
              .fontSize = 12.0F,
              .controlHeight = h - 12.0F,
              .variant = ButtonVariant::Ghost,
              .onClick = [this] { m_quit = true; },
          })
      );
      bar.root->addChild(std::move(row));
      bar.root->setAnimationManager(&bar.animations);
      bar.input.setSceneRoot(bar.root.get());
      bar.surface->setSceneRoot(bar.root.get());
    }

    double refreshHz(const Bar& bar) const {
      const X11Monitor* monitor = m_x11.findMonitor(bar.monitorId);
      return monitor != nullptr ? monitor->refreshHz : 60.0;
    }

    void onPointer(Bar& bar, const PointerEvent& event) {
      const auto x = static_cast<float>(event.sx);
      const auto y = static_cast<float>(event.sy);
      if (std::getenv("NOCTALIA_X11_PROBE_TRACE") != nullptr) {
        std::println(
            "pointer {} type={} x={:.1f} y={:.1f} button=0x{:x} pressed={} axis={} lines={:.2f}", bar.monitorName,
            static_cast<int>(event.type), x, y, event.button, event.pressed, event.axis, event.axisLines
        );
      }
      switch (event.type) {
      case PointerEvent::Type::Enter:
        bar.input.pointerEnter(x, y, event.serial);
        break;
      case PointerEvent::Type::Leave:
        bar.input.pointerLeave();
        break;
      case PointerEvent::Type::Motion:
        bar.input.pointerMotion(x, y, event.serial);
        break;
      case PointerEvent::Type::Button:
        bar.input.pointerButton(x, y, event.button, event.pressed, event.serial, event.time, false);
        break;
      case PointerEvent::Type::Axis:
        bar.input.pointerAxis(
            x, y, event.axis, event.axisSource, event.axisValue, event.axisDiscrete, event.axisValue120, event.axisLines
        );
        break;
      }
    }

    std::string clockText() const {
      const std::time_t now = std::time(nullptr);
      std::tm local{};
      localtime_r(&now, &local);
      char buffer[32];
      std::strftime(buffer, sizeof(buffer), m_seconds ? "%H:%M:%S" : "%H:%M", &local);
      return buffer;
    }

    // One wakeup per displayed change: the next second or the next minute boundary, never a polling interval.
    void scheduleClock() {
      using namespace std::chrono;
      const auto now = system_clock::now();
      const auto period = m_seconds ? duration_cast<milliseconds>(seconds(1)) : duration_cast<milliseconds>(minutes(1));
      const auto sinceEpoch = duration_cast<milliseconds>(now.time_since_epoch());
      const auto delay = period - (sinceEpoch % period) + milliseconds(5);
      m_clockTimer.start(delay, [this] {
        refreshClock();
        scheduleClock();
      });
    }

    void refreshClock() {
      const std::string text = clockText();
      for (auto& bar : m_bars) {
        if (bar->clock != nullptr) {
          bar->clock->setText(text);
        }
      }
    }

    void refreshWmState() {
      const std::string title = activeWindowTitle(m_x11);
      for (auto& bar : m_bars) {
        const X11Monitor* monitor = m_x11.findMonitor(bar->monitorId);
        if (monitor == nullptr) {
          continue;
        }
        if (bar->tags != nullptr) {
          bar->tags->setText(describeTags(m_x11, *monitor));
        }
        if (bar->title != nullptr) {
          bar->title->setText(title);
        }
      }
    }

    X11Connection& m_x11;
    RenderContext& m_render;
    bool m_strut = true;
    bool m_bottom = false;
    bool m_seconds = false;
    bool m_keyboard = false;
    bool m_quit = false;
    std::uint64_t m_rootListener = 0;
    std::uint64_t m_wmEvents = 0;
    Timer m_clockTimer;
    std::vector<std::unique_ptr<Bar>> m_bars;
  };

  // ── Probe output ───────────────────────────────────────────────────────────

  void printProbe(X11Connection& x11, GlSharedContext& gl) {
    const auto& ext = x11.extensions();
    std::println("X11 connection");
    std::println(
        "  screen {} ({}x{}), ui scale {:.2f}", x11.screenNumber(), x11.screenWidth(), x11.screenHeight(), x11.uiScale()
    );
    std::println(
        "  extensions: RandR>=1.5 {}  XInput>=2.2 {}  XFixes {}  Composite {}  Shape {}  XKB {}", ext.randr,
        ext.xinput2, ext.xfixes, ext.composite, ext.shape, ext.xkb
    );
    std::println("  window manager: \"{}\"", x11.windowManagerName());
    std::println("  compositing manager: {}", x11.compositingManagerRunning() ? "running" : "none");
    std::println("  keyboard layout: \"{}\"", x11.currentKeyboardLayoutName());
    std::println("EGL / GLES");
    std::println(
        "  EGL vendor \"{}\", version \"{}\"", eglQueryString(gl.display(), EGL_VENDOR),
        eglQueryString(gl.display(), EGL_VERSION)
    );
    std::println(
        "  render visual 0x{:x}: depth {} ({})", gl.nativeVisualId(), x11.visualDepth(gl.nativeVisualId()),
        x11.isArgbVisual(gl.nativeVisualId()) ? "ARGB, translucent" : "opaque"
    );
    std::println("Monitors (RandR)");
    for (const auto& m : x11.monitors()) {
      std::println(
          "  {:<8} {}x{}+{}+{}  {}x{} mm  {:.2f} Hz{}", m.name, m.width, m.height, m.x, m.y, m.widthMm, m.heightMm,
          m.refreshHz, m.primary ? "  primary" : ""
      );
    }
    std::println("Workspaces");
    const auto names = x11.getStringListProperty(x11.root(), x11.atom("_NET_DESKTOP_NAMES"));
    std::string joined;
    for (const auto& n : names) {
      joined += (joined.empty() ? "" : ", ") + n;
    }
    std::println("  _NET_DESKTOP_NAMES: {}", joined.empty() ? "(none)" : joined);
    const bool vxwmIpc = x11.getStringProperty(x11.root(), x11.atom("_VXWM_MONITORS")).has_value();
    std::println("  VXWM shell IPC (_VXWM_MONITORS): {}", vxwmIpc ? "present" : "absent");
    for (const auto& m : x11.monitors()) {
      const MonitorTags tags = readVxwmMonitor(x11, m);
      if (tags.known) {
        std::println(
            "  {:<8} _VXWM_MON_{}_{}: selected=0x{:x} occupied=0x{:x} urgent=0x{:x}{}  -> {}", m.name, m.x, m.y,
            tags.selected, tags.occupied, tags.urgent, tags.focused ? " focused" : "", describeTags(x11, m)
        );
      } else {
        std::println("  {:<8} {}", m.name, describeTags(x11, m));
      }
    }
    std::println("  active window: \"{}\"", activeWindowTitle(x11));
  }

  // Base colours of the built-in "Noctalia" dark palette (src/theme/builtin_palettes.cpp). The shell resolves the
  // full palette through ThemeService; the probe only needs something visible.
  void installProbePalette() {
    Palette p;
    p.primary = hex("#f7e9a8");
    p.onPrimary = hex("#302c1e");
    p.primaryContainer = lerpColor(hex("#f7e9a8"), hex("#15162e"), 0.7F);
    p.onPrimaryContainer = hex("#f7e9a8");
    p.secondary = hex("#b3b8ed");
    p.onSecondary = hex("#252740");
    p.secondaryContainer = lerpColor(hex("#b3b8ed"), hex("#15162e"), 0.7F);
    p.onSecondaryContainer = hex("#b3b8ed");
    p.tertiary = hex("#a0ddc0");
    p.onTertiary = hex("#1d3029");
    p.tertiaryContainer = lerpColor(hex("#a0ddc0"), hex("#15162e"), 0.7F);
    p.onTertiaryContainer = hex("#a0ddc0");
    p.error = hex("#ed8296");
    p.onError = hex("#3b2029");
    p.errorContainer = lerpColor(hex("#ed8296"), hex("#15162e"), 0.7F);
    p.onErrorContainer = hex("#ed8296");
    p.surface = hex("#15162e");
    p.onSurface = hex("#ece9f4");
    p.onSurfaceVariant = hex("#a5a7c6");
    p.surfaceContainerLow = lerpColor(hex("#15162e"), hex("#20213d"), 0.5F);
    p.surfaceContainer = hex("#20213d");
    p.surfaceContainerHigh = lerpColor(hex("#20213d"), hex("#3e4166"), 0.3F);
    p.surfaceContainerHighest = lerpColor(hex("#20213d"), hex("#3e4166"), 0.6F);
    p.outlineVariant = hex("#3e4166");
    p.shadow = hex("#0b0c1b");
    p.scrim = hex("#000000");
    p.hover = hex("#a0ddc0");
    p.onHover = hex("#1d3029");
    setPalette(p);
  }

  // Reads a window's own (redirected) contents through Composite and writes them as a PAM image. With a compositing
  // manager running this is exactly what the compositor draws, independent of stacking.
  bool snapshotWindow(
      X11Connection& x11, xcb_window_t window, std::uint32_t width, std::uint32_t height,
      const std::filesystem::path& path, std::size_t& opaquePixels
  ) {
    xcb_connection_t* conn = x11.xcb();
    const xcb_pixmap_t pixmap = xcb_generate_id(conn);
    xcb_composite_name_window_pixmap(conn, window, pixmap);
    auto* image = xcb_get_image_reply(
        conn,
        xcb_get_image(
            conn, XCB_IMAGE_FORMAT_Z_PIXMAP, pixmap, 0, 0, static_cast<std::uint16_t>(width),
            static_cast<std::uint16_t>(height), 0xFFFFFFFFU
        ),
        nullptr
    );
    xcb_free_pixmap(conn, pixmap);
    if (image == nullptr) {
      return false;
    }
    const auto* data = xcb_get_image_data(image);
    const int length = xcb_get_image_data_length(image);
    opaquePixels = 0;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f != nullptr) {
      std::fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", width, height);
    }
    for (int i = 0; i + 3 < length; i += 4) {
      // 32-bit ARGB visual, little-endian: B G R A, premultiplied.
      const std::uint8_t a = data[i + 3];
      std::uint8_t rgba[4] = {data[i + 2], data[i + 1], data[i], a};
      if (a > 0) {
        ++opaquePixels;
        for (int c = 0; c < 3; ++c) {
          rgba[c] = static_cast<std::uint8_t>(std::min(255, rgba[c] * 255 / a));
        }
      }
      if (f != nullptr) {
        std::fwrite(rgba, 1, 4, f);
      }
    }
    if (f != nullptr) {
      std::fclose(f);
    }
    std::free(image);
    return true;
  }

  // Mapped windows stacked above `window` that overlap it, top-most first.
  std::vector<std::string> windowsAbove(X11Connection& x11, xcb_window_t window) {
    std::vector<std::string> out;
    xcb_connection_t* conn = x11.xcb();
    auto* tree = xcb_query_tree_reply(conn, xcb_query_tree(conn, x11.root()), nullptr);
    if (tree == nullptr) {
      return out;
    }
    const xcb_window_t* children = xcb_query_tree_children(tree);
    const int count = xcb_query_tree_children_length(tree);
    auto* own = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, window), nullptr);
    bool found = false;
    for (int i = 0; i < count && own != nullptr; ++i) {
      if (children[i] == window) {
        found = true;
        continue;
      }
      if (!found) {
        continue;
      }
      auto* attrs = xcb_get_window_attributes_reply(conn, xcb_get_window_attributes(conn, children[i]), nullptr);
      auto* geo = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, children[i]), nullptr);
      if (attrs != nullptr
          && geo != nullptr
          && attrs->map_state == XCB_MAP_STATE_VIEWABLE
          && geo->x < own->x + own->width
          && geo->x + geo->width > own->x
          && geo->y < own->y + own->height
          && geo->y + geo->height > own->y) {
        auto name = x11.getStringProperty(children[i], x11.atom("_NET_WM_NAME"));
        if (!name.has_value()) {
          name = x11.getStringProperty(children[i], XCB_ATOM_WM_NAME);
        }
        out.insert(
            out.begin(),
            std::format(
                "0x{:x} \"{}\" {}x{}+{}+{}", children[i], name.value_or(""), geo->width, geo->height, geo->x, geo->y
            )
        );
      }
      std::free(attrs);
      std::free(geo);
    }
    std::free(own);
    std::free(tree);
    return out;
  }

  int makeSignalFd() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    return signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
  }

} // namespace

int main(int argc, char** argv) {
  bool demo = false;
  bool strut = true;
  bool bottom = false;
  bool clockSeconds = false;
  bool keyboard = false;
  int seconds = 10;
  std::filesystem::path snapshotDir;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--probe") {
      demo = false;
    } else if (arg == "--demo") {
      demo = true;
      if (i + 1 < argc && std::isdigit(static_cast<unsigned char>(argv[i + 1][0])) != 0) {
        seconds = std::atoi(argv[++i]);
      }
    } else if (arg == "--keyboard") {
      keyboard = true;
    } else if (arg == "--seconds") {
      clockSeconds = true;
    } else if (arg == "--no-strut") {
      strut = false;
    } else if (arg == "--snapshot" && i + 1 < argc) {
      snapshotDir = argv[++i];
    } else if (arg == "--position" && i + 1 < argc) {
      bottom = std::string_view(argv[++i]) == "bottom";
    } else {
      std::println(
          stderr,
          "usage: {} [--probe] [--demo [SECONDS]] [--no-strut] [--keyboard] [--seconds] [--position top|bottom] "
          "[--snapshot DIR]",
          argv[0]
      );
      return 2;
    }
  }

  setApplicationIdentity({.name = "noctalia", .envPrefix = "NOCTALIA"});
  initLogLevelFromEnvironment();
  const std::filesystem::path sourceRoot = NOCTALIA_SOURCE_ROOT;
  paths::setAssetRoots({.application = sourceRoot / "assets", .library = sourceRoot / "lib" / "assets"});

  const double cpuAtStart = cpuSeconds();
  const long rssInitial = rssKiB();
  X11Connection x11;
  std::string error;
  if (!x11.connect(nullptr, error)) {
    std::println(stderr, "error: {}", error);
    return 1;
  }

  const long rssConnected = rssKiB();
  GlSharedContext gl;
  gl.initialize(x11.nativeDisplayHandle(), true);
  x11.setRenderVisual(gl.nativeVisualId());
  const long rssEgl = rssKiB();

  if (!demo) {
    printProbe(x11, gl);
    return 0;
  }

  installProbePalette();
  AsyncTextureCache textures;
  textures.initialize(&gl);
  RenderContext render;
  render.initialize(gl);
  render.setAsyncTextureCache(&textures);
  const long rssRenderer = rssKiB();

  const int signalFd = makeSignalFd();
  Demo app(x11, render, strut, bottom, clockSeconds, keyboard);
  app.start();

  const long rssStart = rssKiB();
  const double cpuAfterStart = cpuSeconds();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  bool quit = false;
  std::uint64_t wakeups = 0;
  while (!quit && !app.quitRequested()) {
    for (auto& fn : DeferredCall::takePending()) {
      if (fn) {
        fn();
      }
    }

    std::vector<pollfd> fds;
    fds.push_back({.fd = DeferredCall::wakeFd(), .events = POLLIN, .revents = 0});
    fds.push_back({.fd = signalFd, .events = POLLIN, .revents = 0});
    const std::size_t xIndex = x11.addPollFds(fds);
    const std::size_t textureIndex = textures.addPollFds(fds);

    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      break;
    }
    int timeout = static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count());
    for (const int t : {TimerManager::instance().pollTimeoutMs(), x11.pollTimeoutMs(), textures.pollTimeoutMs()}) {
      if (t >= 0 && t < timeout) {
        timeout = t;
      }
    }
    if (::poll(fds.data(), fds.size(), timeout) < 0 && errno != EINTR) {
      break;
    }
    ++wakeups;
    if ((fds[0].revents & POLLIN) != 0) {
      DeferredCall::drainWakeFd();
    }
    if ((fds[1].revents & POLLIN) != 0) {
      quit = true;
    }
    x11.dispatch(fds, xIndex);
    textures.dispatch(fds, textureIndex);
    TimerManager::instance().tick();
  }

  if (!snapshotDir.empty()) {
    for (const auto& bar : app.bars()) {
      const auto path = snapshotDir / std::format("bar-{}.pam", bar->monitorName);
      std::size_t opaque = 0;
      const X11Monitor* monitor = x11.findMonitor(bar->monitorId);
      const std::uint32_t pw = monitor != nullptr ? monitor->width - 16 : bar->surface->width();
      if (snapshotWindow(x11, bar->surface->window(), pw, bar->surface->height(), path, opaque)) {
        std::println("snapshot: {} ({} non-transparent pixels)", path.string(), opaque);
      } else {
        std::println("snapshot: reading window 0x{:x} failed", bar->surface->window());
      }
      for (const auto& above : windowsAbove(x11, bar->surface->window())) {
        std::println("snapshot: above bar on {}: {}", bar->monitorName, above);
      }
    }
  }

  const long rssEnd = rssKiB();
  const double cpuEnd = cpuSeconds();
  std::println("demo: {} bar(s); window-manager state events: {}", app.bars().size(), app.wmEvents());
  for (const auto& bar : app.bars()) {
    std::println(
        "demo: bar on {}: window 0x{:x} {}x{} logical, mapped={}, frames rendered={}", bar->monitorName,
        bar->surface->window(), bar->surface->width(), bar->surface->height(), bar->surface->mapped(),
        bar->surface->renderCount()
    );
  }
  std::println(
      "demo: RSS KiB: process start {}, X11 connected {}, EGL initialized {}, renderer {}, bars up {}, end {}",
      rssInitial, rssConnected, rssEgl, rssRenderer, rssStart, rssEnd
  );
  std::println("demo: main loop wakeups during run: {}", wakeups);
  std::println(
      "demo: CPU {:.3f} s setup, {:.3f} s during {} s run", cpuAfterStart - cpuAtStart, cpuEnd - cpuAfterStart, seconds
  );
  app.stop();
  render.cleanup();
  gl.cleanup();
  return 0;
}
