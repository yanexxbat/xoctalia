# Noctalia X11 port: Phase 3 (the shell on X11)

Status (2026-12-08): **the shell runs on X11 and covers what it does on Wayland, including the lock screen, screen
and window capture.** What remains X11-specific is in section 6. Commits from `24e641c` on branch `x11-port`.
Installation: [INSTALL.md](INSTALL.md); Gentoo ebuild in `packaging/gentoo/`.

## 1. What runs on X11

| Component | State | Notes |
| --- | --- | --- |
| Startup, services, config, theme, IPC (`noctalia msg`), `noctalia dmenu` | ✅ | the same binary picks X11 when the session is not Wayland |
| Wallpaper | ✅ | one Desktop-role window per monitor |
| Bar and widgets | ✅ | managed dock with `_NET_WM_STRUT_PARTIAL`; hover, clicks, actions |
| Workspaces | ✅ | VXWM per-monitor tags (switching via `_VXWM_CMD`), or EWMH desktops on other WMs |
| Active window, taskbar, dock items, window switcher | ✅ | EWMH client list; activate/close via `_VXWM_CMD` or EWMH |
| Panels: launcher, control center, setup wizard, clipboard, ... | ✅ | override-redirect windows; Escape and outside clicks close them |
| Settings window | ✅ | a managed window (tiled/floated by the WM); Super+Q / WM_DELETE_WINDOW closes it; dropdowns and menus attach to it. Missing until `c00d01f`: `settings-toggle` did nothing on X11 |
| Popups: tooltips, context menus, dropdowns, tray menus | ✅ | positioned with xdg_positioner rules; grabbing popups take the keyboard |
| OSD, notification toasts | ✅ | |
| Desktop widgets | ✅ | stacked between the wallpaper and application windows |
| Dock | ✅ | one window per monitor; show/hide/toggle |
| Screen and hot corners, plugin layers, idle grace overlay | migrated, not tested live | |
| Idle behaviours (lock/screen-off/commands), live idle, plugin idle watches | ✅ | XSync IDLETIME alarms, event-driven; caffeine respected |
| Night light | ✅ | RandR CRTC gamma; original ramps restored on exit |
| Screen off/on (idle action, lock power-off path) | ✅ | DPMS |
| Clipboard: copy/paste, history, keep content of closed apps | ✅ | CLIPBOARD selection with INCR (the shell does not use PRIMARY on Wayland either) |
| Auto-paste after picking a clipboard/launcher entry | ✅ | XTEST Ctrl+V / Ctrl+Shift+V / Shift+Insert |
| Keyboard layout name, layout/modifier change events, lock keys | ✅ / events not tested live | XKB |
| Keyboard layout cycling (`keyboard-layout-cycle`, lock screen button) | ✅ | locks the next XKB group |
| Cursor shapes, hidden cursor | ✅ / hidden cursor not tested live | xcb-cursor |
| Lock screen | ✅ | the regular lock screen UI on one override-redirect window per monitor; keyboard + pointer grabs; `noctalia-x11-lock-guard` keeps the session locked if the shell dies (section 2a) |
| Screenshots (fullscreen, region), color picker, annotation, lock screen blurred desktop | ✅ | composed from the windows (section 2b) |
| Window capture: switcher thumbnails, `screenshot-window`, annotation window capture | ✅ | GetImage of the client window; windows on hidden workspaces fall back to icons |
| Overlays above application and fullscreen windows | ✅ | re-raised when a foreign top-level maps or restacks; lock surfaces topmost |

## 2. Architecture

The Phase 1 plan was to replace `wl_output*` with a new `OutputHandle` type across the shell. Shell code makes
about 120 `outputs()` calls and 42 `findOutputByWl()` calls, plus seat queries, in hundreds of files. Changing them
all would make the fork hard to rebase (D6). Phase 3 instead plugs X11 in below those call sites, through small
seams that each name the one thing a non-Wayland backend supplies.

| # | Decision | Reason |
| --- | --- | --- |
| D9 | **Foreign display seam.** On X11 the `WaylandConnection` stays unconnected. `X11ShellBackend` implements `ForeignDisplaySource` and feeds the connection its outputs, input events and seat state. The `wl_output*` / `wl_surface*` values involved are opaque identities: addresses of objects the X11 backend owns. | Shell code keeps its keys and queries. Without a display every protocol global stays null; shell code already checks for each one, because compositors differ in what they support. |
| D10 | **`ShellLayerSurface`**: the layer-surface API components use. `LayerSurface` implements it with one-line forwards; `X11LayerSurface` implements it on `X11Surface`. Created with `createShellLayerSurface()`. | Small API (about 38 methods); the forwards keep Wayland on its exact path. |
| D11 | **Separate XCB connection.** The Xlib display is used only by EGL; everything else uses a connection only `X11Connection` reads. | Defensive: Xlib calls from the EGL driver's threads could otherwise pull events into XCB's queue unseen. |
| D12 | **Outside clicks instead of a click shield.** While a panel or grabbing popup exists, the backend watches XInput2 raw button presses. A press outside every popup dismisses grabbing popups; a press outside every shell window closes the panel. Desktop-role windows count as outside. | The Wayland shield draws with shm and layer-shell. Difference: on X11 the click also reaches the window clicked. |
| D13 | **Workspaces from root properties** (`X11WorkspaceBackend`), installed into `WaylandWorkspaces` as a foreign backend. | Event-driven; notifies only on real changes (VXWM rewrites its properties about twice a second). |
| D14 | **`PopupWindow`** (lib/wayland/popup_window.h): the popup API owners use. `PopupSurface` forwards; `X11PopupSurface` positions an override-redirect window itself. Layer parents are recovered from `LayerShell::popupAttach()`, now a named function object readable with `std::function::target<>()`. | Owners (tooltips, menus, dropdowns, tray, dock) need no X11 code. |
| D15 | **Foreign toplevel source**: `WaylandToplevels` accepts toplevels without protocol proxies plus an action sink. `X11Toplevels` fills it from EWMH. | All toplevel consumers (taskbar, active window, switcher, dock, launcher) work unchanged. |
| D16 | **Small service seams** in the Wayland extensions that own a feature: `ShellGlobals` (idle notifications, gamma), `OutputPowerGlobals` (DPMS), `VirtualKeyboardService` (XTEST), `ClipboardService`'s existing `DataControlOps` table (selections). | Each seam is a few lines in shell code; the X11 side lives in `lib/x11` and `src/shell/x11`. |

Backend selection: `NOCTALIA_BACKEND=x11|wayland` forces one. Otherwise X11 is used when `XDG_SESSION_TYPE=x11`,
or when `WAYLAND_DISPLAY` is unset and `DISPLAY` is set. IPC, lock and dmenu socket names derive from the session:
`WAYLAND_DISPLAY`, else `x11-<n>` from `DISPLAY`.

### 2a. Lock screen (D17)

X11 has no ext-session-lock-v1, so `LockScreen` uses a `ForeignSessionLock` (src/shell/lockscreen/foreign_session_lock.h)
when no lock manager exists. `X11SessionLock` (src/shell/x11) implements it like X lockers do:

- `LockSurface` keeps all its UI; on X11 it draws through an `X11LayerSurface` (Overlay, all edges anchored) that the
  lock creates. The Surface frame API it uses is shadowed in `LockSurface` and forwarded there. A new
  `setFrameDoneCallback` (X11Surface, ShellLayerSurface) stands in for wl_surface frame callbacks, which pace the lock
  transitions and the "lock frame is on screen" check before sleep.
- `locked` is sent once every lock window is mapped and an active keyboard grab (owner_events off) plus a pointer grab
  are held. If another client holds a grab for 3 s, the lock fails (`finished`) instead of pretending.
- While locked, no other shell window may take or release a grab (`X11Connection::setInputGrabsReserved`): grabs belong
  to the client, so a closing panel would otherwise end the lock's grab.
- SubstructureNotify on the root while locked: any other window that maps or restacks makes the lock raise itself.
- **Lock guard.** For each lock the shell starts `noctalia-x11-lock-guard` (libexec, detached: double fork + setsid) with
  a socket as stdin: `L` locked, `U` unlocked. If the socket closes without `U` (shell crashed, was killed, or exited
  while locked), the guard maps a black fullscreen window, grabs input (retrying until it gets it), and unlocks only
  after `noctalia-pam-helper` accepts the password. Plain Xlib + XCB RandR + xkbcommon, no configuration.
  Without the guard binary the shell logs a warning and locks anyway (then a crash unlocks).

Remaining X11 limits: VT switching (Ctrl+Alt+Fn) and Ctrl+Alt+Backspace are X server settings (`DontVTSwitch`,
`DontZap` in xorg.conf). No desktop snapshot for the blurred-desktop background or transitions (no screen capture).

Tested live on vxwm + picom: lock in 120 ms on both monitors, typing reaches the password field, the right password
unlocks (windows gone, grabs released, guard exits); `kill -9` of the shell while locked: the guard covers both
monitors and grabs input at once, a wrong password shows "Wrong password.", the right one ends the guard. Tests used a
stand-in for noctalia-pam-helper (`NOCTALIA_PAM_HELPER_PATH`) that accepts one fixed password, so the account's
pam_faillock counter was never touched. `NOCTALIA_X11_LOCK_GUARD_PATH` overrides the guard location.

### 2b. Capture

Reading the root window is not enough under picom on NVIDIA: GL-rendered windows are redirected, and the root's
contents can be minutes old. `captureScreenRect` (`lib/x11/x11_capture.cpp`) instead walks the root's children
bottom to top (QueryTree), reads every viewable InputOutput window of depth 24 or 32 with GetImage (in bands of about
2 M pixels), blends ARGB windows premultiplied, and draws the XFixes cursor on request. Redirection keeps each
window's contents current, so the result matches the screen.

- Output capture: `ScreencopyGlobals::setForeignCapture`, served by `X11ShellBackend::captureOutput` (output-logical
  region to root pixels, clipped). `ScreencopyCapture` runs it synchronously and completes on the next loop turn;
  `captureOutputBlocking` short-circuits to it. The screenshot, color picker and annotation overlays use
  `createShellLayerSurface`, so they become X11 override-redirect windows.
- Window capture: `ImageCaptureGlobals::setForeignToplevelCapture`, served by `X11ShellBackend::captureToplevel`
  (`captureWindowContents`: GetImage of the client window over black). The X11 toplevel handles double as capture
  identities (`WaylandToplevels::setHandlesAreCaptureIdentities`), so `ToplevelInfo::extHandle`,
  `visitExtToplevelHandles` and the `extWindows*` lookups resolve them without ext-foreign-toplevel-list.
- Stacking: `X11ShellBackend` selects SubstructureNotify on the root. After any foreign top-level maps, configures or
  circulates, it raises mapped override-redirect shell windows (overlays, panels, popups in creation order), then lock
  surfaces. This replaces the lock's own root watch and stands in for the overlay layer's guarantee.

### Layers on X11

| Layer-shell | X11 role | Window |
| --- | --- | --- |
| Background | Desktop | override-redirect, `_NET_WM_STATE_BELOW`, bottom of the stack |
| Bottom | Desktop | the same, stacked directly above the wallpaper of its monitor |
| Top with exclusive zone | Dock | managed, `_NET_WM_WINDOW_TYPE_DOCK` + strut (VXWM shows docks without tiling them) |
| Top without, Overlay | Overlay | override-redirect, `_NET_WM_STATE_ABOVE` |
| popups | Popup | override-redirect, positioned by the backend |

## 3. Building and running

X11 dependencies (Gentoo): `x11-libs/libX11`, `x11-libs/libxcb` (provides xcb-randr, -xinput, -xfixes,
-composite, -shape, -xkb, -sync, -dpms, -xtest), `x11-libs/xcb-util-wm`, `x11-libs/xcb-util-cursor`,
`x11-libs/libxkbcommon` with `X`. Configure with `meson setup build -Dx11=enabled`; the default `auto` builds the
backend when all dependencies are found. Build steps and the private dependency prefix are described in PHASE2.md.

```sh
NOCTALIA_BACKEND=x11 noctalia            # or just `noctalia` in an X11 session
```

Running next to another shell (DSS on the test machine) conflicts: it owns `org.freedesktop.Notifications` and
`org.kde.StatusNotifierWatcher` on the session bus, and its bar overlaps Noctalia's.

How the tests ran:
- a private D-Bus session from a config without service directories (otherwise gnome-keyring opens password
  prompts on screen);
- config, state, cache and data in a scratch folder (`[audio] enable_sounds = false`, setup marker present);
- the real `XDG_RUNTIME_DIR`, so PipeWire is visible;
- SIGINT sent to Noctalia itself, and its exit code checked.

`timeout` around `dbus-run-session` doesn't forward signals. Window captures use `import -silent -window`:
without `-silent`, ImageMagick rings the X bell, which PipeWire's x11-bell module plays as a sound.

## 4. Test results

Test machine as in PHASE2.md: VXWM + picom on NVIDIA, HDMI-1 1920x1080 at 240 Hz (primary), HDMI-0 1080x1920 at
60 Hz. Unit tests: 214/214 after every change. `template_hook_async` is a known timing flake under parallel load;
it failed once and passed alone.

| Check | Result |
| --- | --- |
| Shell starts, wallpaper and bar on both monitors | ✅ window captures show the bar with its widgets |
| Clean shutdown | ✅ exit code 0, 0.25-0.5 s after SIGINT. Until `e6696f9` every X11 run segfaulted at shutdown (Wayland calls with a null display after the main loop, then an abort destroying foreign outputs); the earlier "clean shutdown" result in this document was wrong because the harness did not check exit codes. |
| Bar input | ✅ XInput2 events reach the bar; a click on the clock runs its panel action |
| Workspaces | ✅ tags 1-7 on both bars; clicking 2 switched the landscape monitor to tag 2 |
| Active window, taskbar | ✅ title and icon of the focused window (zen); taskbar per monitor; clicking kitty in the taskbar activated it |
| Launcher | ✅ apps with icons, typing filters, Escape and outside click close it |
| Control center, setup wizard | ✅ control center attached below the bar; wizard renders and works |
| Tooltips | ✅ network and volume tooltips below the bar; retarget between widgets; hide on leave |
| Dropdown popup | ✅ the wizard's Mode dropdown opens under its field, takes the keyboard, closes on Escape |
| OSD, toast | ✅ `noctalia msg brightness-osd 60`; `notify-send` toast |
| Desktop widget | ✅ clock widget stacked between wallpaper and application windows |
| Idle | ✅ a 4 s command behaviour fired 4.0 s after its notification was created and resumed on the next pointer motion |
| Night light | ✅ forced on: CRTC ramps warmed (at 3/4: r 49199, g 39709, b 32043); restored to neutral after exit |
| Clipboard | ✅ text in both directions (xclip); 400 KB in via INCR (exact); 1.3 MB in via INCR, adopted when xclip exited and served back via INCR (exact) |
| IPC / dmenu | ✅ `noctalia msg` against `noctalia-x11-0.sock`; dmenu socket listening |
| Screen capture | ✅ fullscreen and region screenshots current (ARGB blended); color picker copied `#0F0F0F`; annotation froze the desktop and saved; the lock transition starts from a captured desktop |
| Window capture | ✅ the switcher shows a live preview of kitty; `screenshot-window` saved the focused window (1896x1022) |
| DPMS | ✅ `dpms-off` → `xset q` "Monitor is Off", `dpms-on` → "On" |
| XTEST auto-paste | ✅ picking a clipboard entry sent Ctrl+Shift+V to a test window that had focus |
| Dock | ✅ one window per monitor (1920x127, 1080x127) with the running kitty; show/hide/toggle. Until `83557d8` `dock-show` crashed (a Wayland roundtrip on a null display). |
| Window switcher | ✅ opens with the keyboard grabbed; Escape closes it and releases the grab |
| Layout cycling | ✅ with `us,de`: XKB group 0 → 1 → 0 |
| Overlay stacking | ✅ a foreign override-redirect window raised over the OSD, and over the lock, was covered again within 300 ms |
| Not tested live | corners, plugin layers, idle grace overlay, layout/modifier events, hidden cursor, RandR hotplug, UI scale ≠ 1 |

## 5. Measurements (full shell, idle, 30 s without input)

| | |
| --- | --- |
| CPU | 20 ms in 30 s (0.07 % of one core); the idle profiler reports 8 ms per 10 s |
| Main loop wakeups | about 5 per second, from `LockKeysPollSource` (keyboard LEDs every 200 ms when the lock-key OSD or widget is enabled, the default; upstream behaviour, identical on Wayland) |
| Memory | RSS 261 MB, PSS 198 MB, private dirty 121 MB, 25 threads |

The figures cover the whole shell (D-Bus services, plugin runtime, icon and font caches, the launcher's app index).
About 20 MB of RSS is Mesa's EGL driver, which glvnd loads next to NVIDIA's (PHASE2.md, section 5).

## 6. Not on X11, and why

| Area | Why | What to use instead / how it could be done |
| --- | --- | --- |
| **Lock screen** | Now ported (section 2a). The limits that remain are X11's own: a VT switch or killing the X server ends any X locker. | `DontVTSwitch` / `DontZap` in xorg.conf |
| Capture of windows on hidden workspaces | most WMs unmap them, and an unmapped window has no contents to read | the switcher shows the app icon |
| Window shapes in capture | rectangular windows assumed; shaped (non-ARGB) windows capture their bounding box | rare with a compositing manager |
| Legacy XEmbed tray icons | Noctalia's tray is StatusNotifierItem (D-Bus), which works unchanged | XEmbed as an optional later item |
| Output configuration (resolution, arrangement) | wlr-output-management | `xrandr` / arandr |
| Fractional per-monitor scale | X11 has one scale (Xft.dpi or `NOCTALIA_X11_SCALE`) | per-monitor scale config, later |

Known differences from Wayland:
- A click that closes a panel or menu also reaches the window it lands on.
- A crash leaves night-light gamma in place, because nothing restores the ramps.
- Override-redirect surfaces are re-raised after a foreign window maps or restacks, so for a moment (one loop turn)
  a newly raised window can be on top.
