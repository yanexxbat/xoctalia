# Noctalia X11 port: Phase 1 report

Status: Phase 1 (analysis) and Phase 2 (X11 foundation, [PHASE2.md](PHASE2.md)) are done on the `x11-port` branch.
Phase 3 (basic shell on X11) is in progress: the shell runs on X11 with bar, wallpaper, workspaces, launcher, panels,
OSD and toasts; see [PHASE3.md](PHASE3.md). Phase 3 replaced the `OutputHandle` plan of section 4.3 with a
foreign-display seam (PHASE3.md, D9).
Analysed revision: noctalia-shell `main` @ `6025fe6` (2026-12-06), `VERSION` = 5.6.0.
VXWM revision: `e3c929a` (identical on github.com/wh1tepearll/vxwm and codeberg.org/wh1tepearl/vxwm).

All statements below come from reading the sources at those revisions. Nothing was
assumed from older (Quickshell/QML) Noctalia releases: v5 is a different program.

---

## 1. Architecture report

### 1.1 What Noctalia v5 actually is

A single native C++23 process (`noctalia`) of ~1 490 files / ~367 k lines. No Qt, no GTK,
no Quickshell. It renders every surface itself with OpenGL ES 2 through EGL, rasterises text
with Pango/Cairo and talks to the compositor with raw `libwayland-client` and generated protocol
code. Config is TOML (hot reload), plugins are Luau.

| Area | Path | Lines | Role |
| --- | --- | ---: | --- |
| UI library | `lib/` | ~51 k | Self-contained static lib `noctalia-ui`: core, render, ui, wayland, i18n, util |
| Shell surfaces | `src/shell/` | ~165 k | Bar, dock, panels, launcher, control center, lock screen, wallpaper, OSDs, settings, desktop widgets |
| Compositor glue | `src/compositors/` | ~15 k | Hyprland, Niri, Sway, Mango, Labwc, dwl, KDE, Umbriel, ext-workspace backends + `CompositorPlatform` facade |
| Services | `src/dbus`, `src/pipewire`, `src/system`, `src/notification`, `src/calendar`, `src/net`, ... | ~90 k | Tray (SNI), MPRIS, NetworkManager, BlueZ, UPower, notification daemon, PipeWire/WirePlumber audio, brightness, battery, weather, calendar |
| App | `src/app/` | ~6 k | `Application` (owns everything), `MainLoop`, poll sources |
| Config/theme/scripting | `src/config`, `src/theme`, `src/scripting` | ~50 k | Schema, overrides, palettes/templates, Luau plugin host |

### 1.2 Runtime structure

* **Event loop** (`src/app/main_loop.cpp`): one `poll()` loop. The Wayland display fd is
  always slot 0; every other service is a `PollSource` (`lib/core/poll_source.h`) contributing
  fds and a timeout. Timers (`TimerManager`) and deferred calls (`DeferredCall`) are integrated.
  Idle = blocked in `poll()`, no periodic wakeups.
* **Surfaces** (`lib/wayland/surface.*`): base class `Surface` owns a `wl_surface`, a
  `RenderTarget` and a strict per-frame phase machine: `PrepareFrame -> Update -> Layout ->
  Render`. Work is requested with `requestUpdate/Layout/Redraw/FrameTick` and paced by
  `wl_surface.frame` callbacks. Derived roles: `LayerSurface` (shell, `src/shell/wayland`),
  `PopupSurface` (xdg_popup), `ToplevelSurface` (xdg_toplevel), `Subsurface`.
* **Rendering** (`lib/render`): `GlSharedContext` (one EGLDisplay + share-group root context),
  `RenderContext` (scene traversal), `GlesRenderBackend` (programs, textures, framebuffers),
  `RenderTarget` (one EGL window surface per Wayland surface), async image decode workers,
  shared texture cache. Scene graph = `Node` tree; input via `InputArea` + `InputDispatcher`.
* **Controls** (`lib/ui/controls`): Label, Button, Box, Flex, ScrollView, Input, VirtualListView,
  ContextMenu, ... composed with `ui::row/column/...` builders. Shell code only uses controls.
* **Shell objects**: `Bar` creates one instance per `wl_output` (`LayerSurface` anchored to an
  edge, exclusive zone), widgets via `WidgetFactory`. Every panel (launcher, control center,
  ...) owns its own layer surface. `LockScreen` uses `ext-session-lock-v1`. `Wallpaper` is a
  background-layer surface per output.
* **Compositor integration**: `CompositorPlatform` aggregates the Wayland extension objects and
  the per-compositor IPC runtimes. Workspaces come through a `WorkspaceBackend` interface
  (`src/compositors/workspace_backend.h`); the dwl backend (tag bitmasks per output) is the
  closest relative of what VXWM needs.

### 1.3 Seams that matter for a port

1. **Render <-> windowing** is narrow. Wayland types appear in exactly three places:
   `GlSharedContext::initialize(wl_display*)` (`eglGetDisplay`),
   `RenderBackend::createSurfaceTarget(wl_surface*)` (`wl_egl_window_create`) and
   `RenderTarget::create(wl_surface*)`. Everything above (`RenderContext`, programs, text,
   textures, scene, animations, controls) is windowing-agnostic.
2. **Surface scheduling** is generic logic wrapped around ~15 `wl_*` calls in `surface.cpp`
   (frame callback, commit, input/opaque region, fractional scale, viewport).
3. **Monitor identity** is `wl_output*` everywhere in shell code (bars, panels, workspaces,
   wallpaper, OSD placement): this is the widest coupling.
4. **Application/MainLoop** hard-wire `WaylandConnection` (display fd slot 0, dispatch, flush).

---

## 2. Wayland-specific dependencies

### 2.1 Library (`lib/`)

| Component | Wayland API | X11 counterpart |
| --- | --- | --- |
| `WaylandConnection` | registry, `wl_compositor`, `wl_subcompositor`, `wl_shm`, `wl_output` + `zxdg_output_v1`, `xdg_wm_base`, `wp_cursor_shape_v1`, `xdg_activation_v1`, `wp_fractional_scale_v1`, `wp_viewporter` | `X11Connection`: Xlib/XCB, RandR 1.5 monitors, Xcursor, `_NET_ACTIVE_WINDOW`, Xft.dpi |
| `WaylandSeat` | `wl_seat`, `wl_pointer` (axis v8/value120), `wl_keyboard` (keymap fd), `wl_touch`, client-side key repeat | XInput2 (smooth scroll valuators), core events, xkbcommon-x11, server-side autorepeat |
| `Surface` | `wl_surface`, frame callbacks, input/opaque regions, fractional scale, viewport | `X11Surface`: ARGB window, timer pacing at monitor refresh, Shape input region |
| `PopupSurface` | `xdg_popup` + grabs | override-redirect window + pointer/keyboard grab |
| `ToplevelSurface` | `xdg_toplevel` | normal managed window (ICCCM/EWMH) |
| `Subsurface` | `wl_subsurface` | child X window or in-surface composition |
| `TextInputService` | `zwp_text_input_v3` (IME) | XIM (not planned initially; xkb compose works) |
| `GlSharedContext` | `eglGetDisplay(wl_display*)` | `eglGetPlatformDisplay(EGL_PLATFORM_X11_KHR)` + 32-bit visual config |
| `GlesSurfaceTarget` | `wl_egl_window` | EGL window surface on an X `Window` |
| `InputDispatcher::setTextInputContext` | `wl_surface*` handle | not needed without IME |
| `lib/ui` popups (context menu, select dropdown, popup chrome) | `PopupSurface` | X11 popup host |

Build: `wayland-client`, `wayland-egl`, `wayland-protocols`, `wayland-scanner`, protocol XMLs in
`lib/protocols` (cursor-shape, text-input-v3) and `protocols/`.

### 2.2 Shell and services (`src/`)

267 files under `src/` reference Wayland types. Main clusters: `shell/bar` 44, `shell/wayland`
34, `shell/dialogs` 12, `shell/dock` 11, `shell/settings` 9, `shell/desktop` 9, `shell/panel` 8,
`shell/lockscreen` 8, `shell/backdrop` 7, `shell/wallpaper` 6, `shell/control_center` 6.

| Feature | Wayland protocol(s) | X11 counterpart |
| --- | --- | --- |
| Bars, panels, dock, OSD, toasts, wallpaper, desktop widgets | `zwlr_layer_shell_v1` (`LayerShell`, `LayerSurface`) | EWMH window types (`DOCK`, `DESKTOP`), `_NET_WM_STRUT_PARTIAL`, `_NET_WM_STATE_ABOVE/BELOW/STICKY`, override-redirect |
| Blur behind surfaces | `ext-background-effect-v1` | compositor rules (picom), alpha-masked blur |
| Lock screen | `ext-session-lock-v1` | override-redirect windows on every monitor + keyboard/pointer grabs (weaker model, see 7) |
| Clipboard + history | `ext-data-control-v1` / `zwlr_data_control_v1` | ICCCM selections, `TARGETS`, `INCR`, XFixes selection-owner notify |
| Taskbar / active window | `zwlr_foreign_toplevel_v1`, `ext-foreign-toplevel-list-v1`, Hyprland toplevel mapping | `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`, `_NET_WM_NAME`, `WM_CLASS`, `_NET_WM_ICON`, `_NET_WM_DESKTOP`, `_NET_WM_STATE` |
| Workspaces | `ext-workspace-v1`, dwl-ipc, KDE virtual desktops, compositor sockets | EWMH desktops; VXWM IPC (section 5) |
| Idle behaviours | `ext_idle_notifier_v1`, idle inhibit | XSync `IDLETIME` alarms / MIT-SCREEN-SAVER, `xcb_screensaver_suspend` |
| DPMS / output power | `zwlr_output_power_management_v1` | DPMS extension |
| Night light | `zwlr_gamma_control_v1` | RandR CRTC gamma |
| Output config | `zwlr_output_management_v1` | RandR |
| Screenshots, capture, colour picker, thumbnails | `zwlr_screencopy_v1`, `ext-image-capture-source` | `xcb_get_image` with MIT-SHM, Composite `NameWindowPixmap` |
| Virtual keyboard / auto-paste | `zwp_virtual_keyboard_v1` | XTEST |
| Focus grab for panels | `hyprland_focus_grab_v1` | `XGrabKeyboard`/`XGrabPointer` |
| Keyboard layout, lock keys | `wl_keyboard` keymap | XKB events |
| Main loop | `wl_display` fd, dispatch, flush | XCB fd, `xcb_poll_for_event`, `xcb_flush` |

---

## 3. Reusable components

Usable on X11 unchanged (or after the three render seams):

* **Whole rendering stack**: `RenderContext`, `GlesRenderBackend`, all GLES programs (rect with
  concave/convex corners, blur, glyph, image, spinner), text (Pango/Cairo), `TextureManager`,
  `AsyncTextureCache`, `SharedTextureCache`, codecs (Wuffs, WebP, JPEG XL, librsvg, libheif).
* **Scene and input**: `Node`, `InputArea`, `InputDispatcher` (takes plain coordinates, Linux
  `BTN_*` codes and XKB keysyms; X11 events convert directly), `AnimationManager`.
* **Controls and theme**: everything in `lib/ui`, palettes, style, glyph registry, fonts.
* **Core**: `PollSource`, `TimerManager`, `DeferredCall`, logging, file watching (inotify),
  process spawning, i18n, string utils.
* **Services** (no Wayland in them): D-Bus (StatusNotifier tray, DBusMenu, MPRIS, NetworkManager,
  BlueZ, UPower, logind, polkit agent, `org.freedesktop.Notifications` daemon), PipeWire/WirePlumber
  audio, brightness (sysfs/DDC), battery, system monitor, weather, calendar, launcher (desktop
  entries, fzy scoring, qalculate), config + hot reload, themes + templates (matugen-like Material
  colour utilities), Luau plugins, IPC CLI, PAM helper (`noctalia-pam-helper`).
* **Shell widget content**: widgets, panels and their layout code are reusable once they are
  hosted by an X11 surface instead of a `LayerSurface` (see 4.3).

---

## 4. Proposed X11 backend architecture

### 4.1 Layers

```
            src/shell (bar, panels, launcher, ...)      unchanged widget/panel code
                         |
            ShellSurface host interface (Phase 3)        LayerSurfaceConfig semantics
               /                         \
   src/shell/wayland/LayerSurface     src/x11/X11LayerSurface        (adapter)
               |                            |
       lib/wayland/Surface             lib/x11/X11Surface            ARGB window, roles, EWMH,
               |                            |                         struts, scheduler, input
       lib/wayland/WaylandConnection   lib/x11/X11Connection         XCB+Xlib, atoms, RandR,
               \                            /                         XI2/XKB, cursors, poll source
                 lib/render  (NativeDisplayHandle / NativeWindowHandle: Wayland | X11)
                         |
                       EGL + GLES2
```

* **`lib/render` (shared, minimal diff)**: `NativeDisplayHandle` and `NativeWindowHandle`
  (`render/native_handles.h`) replace the raw `wl_display*` / `wl_surface*` at the three seams.
  The old `wl_*` overloads stay and forward, so no Wayland caller changes. `GlesRenderBackend`
  gets an X11 window target next to the unchanged Wayland one. `GlSharedContext` picks an EGL
  config whose native visual is 32-bit ARGB on X11 so windows can be translucent.
* **`lib/x11` (new, optional, `-Dx11=enabled|auto|disabled`)**: no dependency on `lib/wayland`
  or `src/`.
  * `X11Connection`: one Xlib `Display` (EGL wants it) whose XCB connection owns the event queue;
    atom cache; RandR 1.5 `GetMonitors` with hot-plug notifications and refresh rates; XKB keymap
    and state via xkbcommon-x11; XInput2 pointer events; XFixes; Composite and compositing-manager
    detection (`_NET_WM_CM_Sn`); cursor themes via xcb-cursor; implements `PollSource`.
  * `X11Surface`: same public contract as `Surface` (`requestUpdate/Layout/Redraw/FrameTick`,
    phase callbacks, `setSceneRoot`, `setRenderContext`, `setAnimationManager`). Roles:
    `Dock` (bar: `_NET_WM_WINDOW_TYPE_DOCK` + strut), `Desktop` (wallpaper / desktop widgets,
    kept below), `Overlay` (panels, launcher, OSD, toasts: override-redirect), `Popup`
    (menus: override-redirect + grabs), `Normal` (settings window). Geometry from anchor +
    margins + size inside a RandR monitor, like layer-shell.
* **`src/x11` (Phase 3+)**: `X11Platform` (counterpart of `CompositorPlatform`), `X11LayerSurface`
  adapter, `X11Clipboard`, `X11ScreenLock`, `EwmhToplevels`, `EwmhWorkspaceBackend`,
  `VxwmWorkspaceBackend`, `X11Idle` (XSync), and an X11 main-loop variant.

### 4.2 Decisions

| # | Decision | Reason |
| --- | --- | --- |
| D1 | Xlib for EGL plus XCB for everything else (`XGetXCBConnection`, `XCBOwnsEventQueue`) | NVIDIA's EGL supports `EGL_PLATFORM_X11_KHR` (Xlib `Display*`) everywhere; XCB platform support is newer and not universal. XCB gives asynchronous requests and a clean fd. |
| D2 | `X11Surface` is its own class and does not derive from `Surface` | `Surface` is tied to `WaylandConnection&` and `wl_surface` frame callbacks. Refactoring it can't be regression-tested here (no Wayland compositor on this machine any more). A separate class keeps the Wayland path byte-for-byte unchanged. The scheduler contract (phases, request flags, first-frame hold) is mirrored, and a shared host interface comes in Phase 3. |
| D3 | Frame pacing with a one-shot timer at the monitor refresh rate, only while animating; swap interval 0 | X11 has no `wl_surface.frame`. The compositor (picom) already vsyncs. Idle means no timers and no wakeups. Present-extension completion events are a possible later refinement. |
| D4 | Bar = managed-but-unmanaged dock window with `_NET_WM_STRUT_PARTIAL`; panels/menus = override-redirect | Upstream VXWM maps strut windows without tiling them and reserves their space (`modules/externalbars`); it ignores override-redirect windows completely. |
| D5 | Scale on X11 = configured per-monitor scale, default from `Xft.dpi` / 96 | X11 has no per-surface scale protocol. |
| D6 | Keep the port as a long-lived branch with the smallest possible diff in shared code | `SCOPE.md` defines Noctalia as a native Wayland shell, so upstream acceptance is unlikely. |
| D7, D8 | Phase 2 additions (OnDemand focus handling, probe palette) | see [PHASE2.md](PHASE2.md) §7 |

### 4.3 Hosting existing shell code on X11 (Phase 3 plan)

Shell objects talk to `LayerSurface` (48 files) and use `wl_output*` as the monitor key. The plan
is a mechanical, per-surface migration:

1. Introduce `OutputHandle` (opaque, platform-neutral id) plus lookup helpers; on Wayland it wraps
   `wl_output*`, on X11 a RandR monitor id.
2. Extract `ShellLayerSurface` (the subset of `LayerSurface` that shell code calls: config,
   `requestSize`, `setAnchorAndSize`, `setLayer`, `setMargins`, `setExclusiveZone`,
   `setClickThrough`, `setKeyboardInteractivity`, `setBlurRegion`, plus `Surface` scheduling).
   `LayerSurface` implements it unchanged; `X11LayerSurface` implements it on `X11Surface`.
3. Migrate in this order: Bar, Wallpaper, Launcher panel, Control Center, Notification toasts, OSD,
   Lock screen, Dock, Desktop widgets.

---

## 5. VXWM integration strategy

### 5.1 What upstream VXWM provides (verified in `vxwm.c`, `modules/`)

* dwm model: per-monitor tag bitmasks (`tagset`), 9 tags by default, `INFINITE_TAGS` canvases.
* EWMH (`EWMH_TAGS`): `_NET_NUMBER_OF_DESKTOPS`, `_NET_DESKTOP_NAMES`, `_NET_CURRENT_DESKTOP`
  (highest set bit of the *selected monitor only*), `_NET_WM_DESKTOP` per client,
  `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`, `_NET_SUPPORTING_WM_CHECK`.
* `EXTERNAL_BARS`: windows with `_NET_WM_STRUT(_PARTIAL)` are mapped unmanaged and reserve space
  per monitor.
* Override-redirect windows are ignored.
* **Missing**: no handling of `_NET_CURRENT_DESKTOP` client messages (no workspace switching from
  a bar); `_NET_ACTIVE_WINDOW` client messages only set the urgency hint (no focusing); no
  per-monitor workspace state; no occupied/urgent tag export beyond `_NET_WM_DESKTOP`; no IPC.
  Dock-type windows without struts get tiled like normal clients.

### 5.2 What the local build (`~/src/vxwm`, uncommitted patches) adds

* Root property `_VXWM_MON_<x>_<y>` per monitor: `"<seltags> <occ> <urg> <floating> <cx> <cy> <selected>"`.
* `$XDG_RUNTIME_DIR/vxwm/state.json` (full monitor and client dump on every bar redraw).
* `_VXWM_CMD` client message on the root window (ws, movews, activate, close, float, fullscreen,
  layout, refresh, xrdb).
* Dock windows are left unmanaged; `_NET_WM_STATE_BELOW` docks are lowered; `_NET_ACTIVE_WINDOW`
  focuses.

### 5.3 Proposed minimal IPC (X11-native, no sockets)

State goes through root-window properties and `PropertyNotify`, so updates are event-driven with no
polling and no files. Commands go through client messages to the root window, like EWMH. Access
control is the X server's: any client that could send these could already inject input via XTEST.

* New module `modules/shellipc` (`SHELL_IPC 1` in `modules.h`), about 150 lines of C:
  * `_VXWM_MONITORS` (`UTF8_STRING`, versioned, one line per monitor, monitor order = vxwm order):
    `1 <index> <x> <y> <w> <h> <seltags> <occtags> <urgtags> <selected> <layout-symbol>`.
    Written from `drawbar()`/`arrange()` only when the text changes.
  * `_VXWM_COMMAND` client message: `l[0]` opcode, `l[1]` monitor index (-1 = selected), `l[2]`
    argument, `l[3]` window. Opcodes: `VIEW`, `TOGGLEVIEW`, `TAG`, `FOCUS_WINDOW`, `CLOSE_WINDOW`,
    `SET_LAYOUT`, `FOCUS_MONITOR`. All arguments validated (monitor index range, `& TAGMASK`,
    window must be a managed client).
  * EWMH fixes that help every bar: honour `_NET_CURRENT_DESKTOP` client messages and focus on
    `_NET_ACTIVE_WINDOW` from pagers (source indication 2).
* Noctalia side, by priority:
  1. `VxwmWorkspaceBackend` on `_VXWM_MONITORS` / `_VXWM_COMMAND` (full per-monitor tags).
  2. Compatibility with the current local build: `_VXWM_MON_<x>_<y>` (matched to RandR monitors
     by origin) + `_VXWM_CMD` (`1` = ws, `3` = activate), so it works before vxwm is rebuilt.
  3. `EwmhWorkspaceBackend` for upstream VXWM and other EWMH window managers (read-only on
     upstream VXWM because of the missing client-message handling).
* Window tracking: `_NET_CLIENT_LIST` + `PropertyNotify` on each client (`_NET_WM_NAME`,
  `WM_CLASS`, `_NET_WM_DESKTOP`, `_NET_WM_STATE`, `_NET_WM_ICON`), active window from
  `_NET_ACTIVE_WINDOW`. Monitor assignment from window geometry vs RandR monitors.

---

## 6. Roadmap

| Phase | Content | Done when |
| --- | --- | --- |
| 2 Foundation ✅ ([PHASE2.md](PHASE2.md)) | render native handles, X11 EGL path, `lib/x11` connection/monitors/input/cursor, `X11Surface` roles + scheduler, `noctalia-x11-probe` tool | a Noctalia-rendered translucent bar with real controls shows on every RandR monitor under VXWM, reacts to hover/click, idles with no wakeups; measured RSS/CPU |
| 3 Basic shell | `OutputHandle`, `ShellLayerSurface`, X11 main loop in `Application`, Bar + workspace widget + clock + tray (SNI) + active title, Wallpaper, Launcher | `noctalia` starts on X11 with bar, wallpaper and launcher from the normal config |
| 4 Full shell | Control Center (PipeWire volume, brightness, NM, BlueZ, UPower, session menu), notifications (daemon already generic) + toasts + history, media (MPRIS), widgets, X11 lock screen (separate process + PAM helper), clipboard history (XFixes) | daily-drivable session |
| 5 VXWM | `shellipc` vxwm module, `VxwmWorkspaceBackend`, EWMH toplevels/taskbar, multi-monitor tests with the real two-monitor setup (landscape 240 Hz + rotated portrait) | tag clicks, active window, urgent tags correct on both monitors |
| 6 Optimisation | idle profile (`NOCTALIA_IDLE_PROFILE`), heaptrack/ASan runs, RSS and CPU numbers per surface, render-on-demand audit, ebuild | numbers published in `docs/x11-port/PERFORMANCE.md` |

Each phase ends with a build of both backends, the existing test suite, and a live test on VXWM.

---

## 7. Blockers and risks

| Risk | Impact | Mitigation |
| --- | --- | --- |
| Four build dependencies are not installed (`sdbus-c++`, `libsodium`, `libqalculate`, `nlohmann_json`) and installing them needs root | full shell can't build | private prefix via `~/src/noctalia-x11-deps/build-deps.sh`; Gentoo: `emerge -av dev-cpp/nlohmann_json dev-cpp/sdbus-c++ dev-libs/libsodium sci-libs/libqalculate` |
| No Wayland compositor on this machine (Hyprland removed 2026-12-06) | Wayland regressions can only be caught by compiling and by unit tests | keep shared-code diffs mechanical; old overloads forward unchanged |
| 267 shell files use Wayland types, mostly `wl_output*` and `LayerSurface` | biggest cost of Phase 3; large diff against upstream | `OutputHandle` + `ShellLayerSurface`, migrated one surface at a time |
| Upstream scope (`SCOPE.md`: native Wayland shell) | port stays a fork | minimal shared diff, regular rebases |
| X11 lock screen is weaker than `ext-session-lock-v1`: a crashing locker unlocks the session; grabs fail while another client holds one; override-redirect popups can stack above it | security | run the locker as a separate small process with the existing PAM helper; retry grabs; re-raise on any `MapNotify`/`ConfigureNotify` of other override-redirect windows; consider the Composite overlay window (xsecurelock model) |
| NVIDIA EGL on X11: `__GL_SYNC_TO_VBLANK` can force blocking swaps; one surface per monitor with different refresh rates (240 Hz + 60 Hz) | stutter / serialized swaps | swap interval 0, measure swap times (existing slow-swap logging), Present-based pacing if needed |
| No per-surface fractional scale on X11 | blurry or wrong-size UI on mixed-DPI setups | per-monitor scale config; both local monitors are ~1x |
| Blur depends on the compositor | look | picom rules; the local `picom-vxwm` alpha-masked blur matches Noctalia's rounded panels |
| Legacy XEmbed tray (`_NET_SYSTEM_TRAY_S0`) not implemented by Noctalia | tray icons of old apps missing | SNI (D-Bus) works unchanged; XEmbed as an optional later item |
| IME (text-input-v3) has no X11 implementation | no input methods (dead keys via xkb compose still work) | XIM later if needed |
| Screenshot/capture features use Wayland screencopy | features missing until reimplemented | MIT-SHM `GetImage` in Phase 4+ |
| Testing on the live `:0` session (no Xvfb/Xephyr installed) | test windows appear on the real desktop | short, non-grabbing test runs, checked for running games first; `x11-base/xorg-server[xvfb,xephyr]` would allow isolated tests |
