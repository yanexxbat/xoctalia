# Noctalia X11 port: Phase 2 (X11 foundation)

Status: **done**, on branch `x11-port` (commits `13f8e98`..`c9d5fed`), tested 2026-12-07.
Phase 2 delivers the X11 backend library and a test tool. It is **not** a shell yet:
the `noctalia` binary still runs on Wayland only. Hosting the shell on X11 is Phase 3
(see [REPORT.md](REPORT.md) §4.3 and §6).

## 1. What was built

| Part | Files | Notes |
| --- | --- | --- |
| Platform-neutral render handles | `lib/render/native_handles.h`, `gl_shared_context.*`, `backend/render_backend.h`, `backend/gles_render_backend.*`, `render_target.*` | `NativeDisplayHandle` / `NativeWindowHandle` carry either Wayland or X11 handles. The old `wl_display*` / `wl_surface*` overloads remain and forward, so Wayland callers are unchanged. On X11 the EGLConfig is chosen by native visual (32-bit ARGB). |
| Shared input types | `lib/core/input/input_events.h`, `input_rect.h` | `PointerEvent`, `KeyboardEvent` and `InputRect` moved out of `lib/wayland` unchanged; the Wayland headers include them. |
| X11 connection | `lib/x11/x11_connection.*` | Xlib display for EGL, XCB event queue, a `PollSource`. Atoms, RandR 1.5 monitors with refresh rates and debounced hotplug, XInput2.2 pointer with smooth scrolling, xkbcommon-x11 keyboard with compose, XFixes compositing-manager watch, Xft.dpi scale, xcb-cursor, root property listeners, global (raw) button listener. |
| X11 surface | `lib/x11/x11_surface.*` | ARGB window with layer-shell-style anchors, margins and exclusive zone. Roles: Dock (`_NET_WM_STRUT_PARTIAL`), Desktop, Overlay, Popup, Normal. Shape input regions; keyboard modes None / OnDemand (focus) / Exclusive (grab). Same PrepareFrame → Update → Layout → Render contract as the Wayland `Surface`, frames paced at the monitor's refresh rate. |
| Build | `meson_options.txt` (`x11` feature, `auto`), `lib/meson.build`, `meson.build` | Static library `noctalia-ui-x11`; `noctalia-x11-probe` (not installed). |
| Test tool | `tools/x11-probe/main.cpp` | `--probe`: environment report, no windows. `--demo`: a Noctalia-rendered bar on every monitor. |

The shared-code diff is 228 added and 57 removed lines in 12 existing files.

## 2. Building

Dependencies (Gentoo packages, verified with `qfile` on the test machine):

| pkg-config | Gentoo package | Tested version |
| --- | --- | --- |
| `x11`, `x11-xcb` | `x11-libs/libX11` | 1.8.14 |
| `xcb`, `xcb-randr`, `xcb-xinput`, `xcb-xfixes`, `xcb-composite`, `xcb-shape`, `xcb-xkb` | `x11-libs/libxcb` | 1.17.0 |
| `xcb-icccm` | `x11-libs/xcb-util-wm` | 0.4.2 |
| `xcb-cursor` | `x11-libs/xcb-util-cursor` | 0.1.6 |
| `xkbcommon-x11` | `x11-libs/libxkbcommon` (with `X`) | 1.13.2 |
| `egl`, `glesv2` | `media-libs/libglvnd` + the GPU driver | 1.5 / 3.2 |

The rest of Noctalia's dependencies are unchanged. Four of them were missing on the test
machine and were built into a private prefix, because installing packages needs root:

```sh
~/src/noctalia-x11-deps/build-deps.sh   # nlohmann_json, libsodium, sdbus-c++ (elogind), libqalculate
# or, as root:  emerge -av dev-cpp/nlohmann_json dev-cpp/sdbus-c++ dev-libs/libsodium sci-libs/libqalculate
```

```sh
export PKG_CONFIG_PATH=$HOME/src/noctalia-x11-deps/prefix/lib/pkgconfig:$HOME/src/noctalia-x11-deps/prefix/share/pkgconfig
meson setup build -Dx11=enabled      # 'auto' builds it when every X11 dependency is found
ninja -C build
LD_LIBRARY_PATH=$HOME/src/noctalia-x11-deps/prefix/lib meson test -C build
```

## 3. Running the probe

```sh
export LD_LIBRARY_PATH=$HOME/src/noctalia-x11-deps/prefix/lib   # only with the private prefix
./build/noctalia-x11-probe                  # report; creates no windows
./build/noctalia-x11-probe --demo 30        # bars for 30 s; Ctrl+C or the Quit button ends it
```

Demo options: `--no-strut` (don't reserve space), `--position bottom`, `--keyboard` (bars take
focus on click), `--seconds` (clock with seconds, redraws every second), `--snapshot DIR`
(at the end, read every bar back through Composite into `DIR/bar-<monitor>.pam`).
Set `NOCTALIA_X11_PROBE_TRACE=1` to print pointer, key and focus events, and
`NOCTALIA_LOG_LEVEL=debug` for backend logs.

## 4. Test results

Test machine: Ryzen 7 5700X, RTX 3060 (NVIDIA 595.112.07), Gentoo, OpenRC, kernel 6.18.
Session: VXWM (`~/src/vxwm`, local patches) + picom-vxwm. Monitors: HDMI-1 1920x1080 at 240 Hz
(primary, at +1080+420), HDMI-0 1080x1920 at 60 Hz (rotated, at +0+0). No Xvfb or Xephyr is
installed, so live tests ran on the real `:0` session, in short runs, after checking that no
game was running.

### 4.1 Unit tests

`meson test -C build`: **214/214 passed** with the X11 backend enabled. Before the port, the
baseline was 213/214: `template_hook_async` failed its `elapsed < 0.5` timing check under 16
parallel test processes. That is a timing flake unrelated to the port.

### 4.2 Live tests on VXWM

| Feature | Result | How it was checked |
| --- | --- | --- |
| Connection, extensions | ✅ | RandR 1.5, XInput 2.2, XFixes, Composite, Shape and XKB all detected |
| WM / compositor detection | ✅ | `_NET_SUPPORTING_WM_CHECK` → "vxwm"; `_NET_WM_CM_S0` owner → compositor running |
| EGL on X11 | ✅ | NVIDIA EGL 1.5, GLES 3.2; visual 0x82, depth 32 (ARGB) |
| Monitor detection | ✅ | both monitors with correct geometry, physical size, refresh rate (240 / 60 Hz) and primary flag |
| Keyboard layout | ✅ | "German" from xkbcommon-x11 |
| Window creation and mapping | ✅ | one bar per monitor, mapped, nothing stacked above them (query-tree check) |
| Rendering | ✅ | Composite read-back of both bars shows the expected translucent rounded bar: glyph, workspaces, active window title, monitor info, clock, Quit button |
| Translucency | ✅ | read-back has a per-pixel alpha (rounded corners are transparent) |
| VXWM workspace state | ✅ | `_VXWM_MON_<x>_<y>` parsed per monitor; the bar label updates on root `PropertyNotify` |
| Struts (`_NET_WM_STRUT_PARTIAL`) | ✅ | while the bar runs, the tiled terminal moves from 32 to 48 px below the monitor top (40 px bar + 8 px margin; VXWM keeps the larger reservation per edge, plus its 10 px gap) and back after exit |
| Pointer: enter / motion / buttons | ✅ | XI2 events traced; clicking Quit ends the demo. 14 of 14 consecutive runs passed; see §6 for two earlier misses |
| Hover | ✅ | read-back with the pointer over Quit shows the hover colour |
| Animations / frame pacing | ✅ | hover-in plus hover-out (2 × 100 ms) rendered 48 frames on the 240 Hz monitor (2 × 24); the other bar rendered 1 |
| Keyboard (OnDemand focus) | ✅ | click → FocusIn; `a`, Shift+B, Ctrl+X arrive with correct keysyms, text and modifiers |
| Focus handback | ✅ | clicking the terminal moves focus back to it; a bar that exits while focused also returns it |
| Idle | ✅ | see §5 |
| On-screen result | ✅ | checked by the user on the physical monitors (2026-12-07, `--demo 600` with struts): translucent rounded bars on both monitors, tag label follows tag switches, Quit hover fades in |

## 5. Measurements

These are probe numbers (two bars, one EGL context), not numbers for the full shell. They
were measured with `/proc/<pid>/{status,stat,smaps_rollup,task}` and by the probe itself.

**Memory.** RSS after each setup stage (default glvnd setup):

| Stage | RSS |
| --- | --- |
| process start (binary + libraries) | 11.5 MB |
| X11 connected | 12.7 MB |
| EGL initialised | 70.3 MB |
| renderer initialised (shaders, atlases) | 87.6 MB |
| bars running, after a few seconds | 93–98 MB |

`smaps_rollup` during the demo: RSS 93.3 MB, **PSS 60.2 MB**, private dirty 23.8 MB, anonymous 20.5 MB.
The largest mappings are driver code: `libnvidia-gpucomp` 21.9 MB, **`libLLVM` 16.8 MB**,
`libnvidia-eglcore` 10.8 MB. The heap is 7.7 MB.

`libLLVM` comes from Mesa's EGL vendor, which glvnd loads next to NVIDIA's even though the
NVIDIA GPU does the rendering. Restricting glvnd to the NVIDIA vendor
(`__EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/10_nvidia.json`) measured
**RSS 73.4 MB, PSS 40.4 MB**, private dirty 20.0 MB, with no visible difference. Noctalia does
not set this itself, because it would break hybrid-GPU and Mesa systems. It is a per-machine
tweak for NVIDIA-only setups, and it applies to the Wayland build as well.

**CPU and wakeups.**

| Scenario | Result |
| --- | --- |
| Setup (connect, EGL, renderer, two bars) | 0.10–0.13 s CPU |
| Idle bar (minute clock), 20 s, nothing changing | 3 context switches on the main thread, 0 on the 5 other threads (NVIDIA, pango) |
| Idle bar, 58 s, while the WM was active (terminal title changing) | 50 ms CPU (0.09 % of one core), 72 main-loop wakeups in 62 s, 16 frames per bar (one per real title change) |
| Seconds clock, 25 s, two bars | 0.21 s CPU (0.9 % of one core), 51 frames per bar |

Nothing in the backend polls: with no input, no property change and no animation, the
process blocks in `poll()` indefinitely.

## 6. Limitations and things not verified

- **The Wayland backend could not be run.** There is no Wayland compositor on this machine any
  more (Hyprland was removed on 2026-12-06). It builds, and the 214 unit tests pass; the shared
  changes are mechanical (old overloads forward, unchanged EGL path). It still needs a run on
  a Wayland session.
- **Screen capture of the final composited output did not work.** `maim` and other tools that
  read the root window returned a stale frame (the clock in it was 12 minutes old) under
  picom on NVIDIA. Rendering was therefore verified by reading each window's own contents
  through Composite, which is the image picom composites, together with mapped state and stacking.
  The user then confirmed the result on the physical screen (§4.2).
- **Two clicks were missed early on.** The first two click tests (right after a strut run) got an
  XI2 Enter but no Motion or Button events, so the Quit click was lost. The cause was not
  found: 14 later runs, including directly after strut runs and with the managed strut
  window, all passed. A pointer grab by another client at that moment would explain it, but
  this is unconfirmed.
- **Not exercised live:** Exclusive keyboard grabs (launcher and lock screen mode, Phase 3), Shape
  input regions and click-through, cursor shape changes (cursors are set, but the visible
  cursor wasn't checked), RandR hotplug or rotation at runtime, UI scale ≠ 1, 60 Hz pacing
  under animation (only 240 Hz was counted), core-protocol input without XInput2.
- **VXWM rewrites `_VXWM_MON_*` with unchanged values** about twice a second (16 identical
  rewrites in 8 s). Every rewrite wakes any listener. The probe's labels ignore unchanged
  text, so no frames are drawn, but each event still costs a property read. The proposed
  `shellipc` module (REPORT.md §5.3) should only write on change.
- **OnDemand focus depends on WM behaviour.** dwm and VXWM ignore FocusIn on unmanaged windows
  and don't re-focus the selected client on enter or click. The surface therefore returns focus
  itself on an outside click (§7, D7). Other WMs may need adjustments; this was only tested on
  VXWM.
- The demo tracks `_NET_ACTIVE_WINDOW` but not title changes of the active window itself.
  That belongs to the toplevel tracking in Phase 5.

## 7. Decisions added in Phase 2

| # | Decision | Reason |
| --- | --- | --- |
| D3 (refined) | After a frame, arm the next-frame timer only if the render succeeded; with nothing scheduled the surface returns without a timer | an unmapped window or a failed EGL surface must not turn the frame timer into a busy loop |
| D7 | OnDemand keyboard = `XSetInputFocus` with the click's timestamp, plus a temporary XInput2 raw-button listener on the root window that hands focus back to `_NET_ACTIVE_WINDOW` on a click outside the surface; Exclusive = keyboard grab | a grab released only on unmap kept the keyboard on the bar. dwm and VXWM leave the focus alone (FocusIn is watched only on their clients) but also never take it back for the already selected client. Raw events are selected only while a surface has focus, so they cost nothing otherwise. |
| D8 | The probe installs the built-in "Noctalia" dark palette itself | `lib/ui`'s global palette is zero-initialised (everything transparent) until the shell's `ThemeService` sets it; Phase 3 runs the real `ThemeService` |

## 8. Next: Phase 3

`OutputHandle` and `ShellLayerSurface` (one interface over `LayerSurface` and `X11Surface`), an
X11 branch in `Application` startup, then Bar → Wallpaper → Launcher on X11 from the
normal configuration. The details are in REPORT.md §4.3 and §6.
