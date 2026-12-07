# Noctalia X11 port: Phase 3 (basic shell on X11)

Status (2026-12-07): **the shell runs on X11.** Bar, wallpaper, launcher, panels, OSD and toasts work under
VXWM. Window tracking (active window, taskbar), popups and the lock screen do not exist on X11 yet (section 6).
Commits: `24e641c`..`cb3d583` on branch `x11-port`.

## 1. What runs on X11

| Component | State | Notes |
| --- | --- | --- |
| Startup, services, config, theme | ✅ | the same `noctalia` binary; picks X11 when the session is not Wayland |
| Wallpaper | ✅ | one Desktop-role window per monitor |
| Bar | ✅ | managed dock with `_NET_WM_STRUT_PARTIAL`; widgets, hover, clicks, actions |
| Workspaces widget | ✅ | VXWM per-monitor tags, or EWMH desktops on other WMs; switching works on the local VXWM build |
| Panels: launcher, control center, setup wizard, ... | ✅ | override-redirect windows; Escape and outside clicks close them |
| Launcher keyboard input | ✅ | keyboard grab while open (Exclusive) |
| OSD | ✅ | tested with `noctalia msg brightness-osd 60` |
| Notification toasts | ✅ | the notification daemon was already generic |
| Dock, screen and hot corners, desktop widgets, plugin layers, window switcher, idle grace overlay | migrated, not tested live | on ShellLayerSurface like the rest |
| Lock key state (caps/num/scroll) | ✅ | kernel LEDs as on Wayland; XKB as fallback |

## 2. Architecture

The Phase 1 plan was to replace `wl_output*` with a new `OutputHandle` type across the shell. The code has about
120 `outputs()` calls, 42 `findOutputByWl()` calls and dozens of seat queries spread over hundreds of files.
Changing them all would make the fork hard to rebase (D6). Phase 3 instead plugs X11 in below those call sites.

| # | Decision | Reason |
| --- | --- | --- |
| D9 | **Foreign display seam.** On X11 the `WaylandConnection` stays unconnected. `X11ShellBackend` implements a new `ForeignDisplaySource` and feeds the connection its outputs (`setForeignOutputs`), input events (`dispatchForeign*`) and seat state (last pointer surface, modifiers, keyboard layout, lock keys, cursor). The `wl_output*` / `wl_surface*` values involved are opaque identities: addresses of objects the X11 backend owns. | Shell code keeps its keys and queries unchanged. The identities never reach libwayland. Without a display every protocol global stays null, and the shell already checks for each one, because compositors differ in what they support. Only 14 direct `wl_surface_*`/`wl_output_*` calls exist in `src/` outside the protocol modules, all in components that need protocol objects anyway. |
| D10 | **`ShellLayerSurface`** (`src/shell/surface`) is the layer-surface API shell code uses. `LayerSurface` implements it with one-line forwards to `Surface`; `X11LayerSurface` implements it with an `X11Surface`. Components create surfaces with `createShellLayerSurface()`. | The surface API used by components (about 38 methods) is small. The forwards keep Wayland on its exact code path. |
| D11 | **Separate XCB connection.** The Xlib display is used only by EGL; everything else uses a separate `xcb_connect()` that only `X11Connection` reads. | With a shared socket, Xlib calls from the EGL driver, possibly from its own threads, could pull our events into XCB's queue without waking the main loop. This was not observed as a bug; it is defensive. |
| D12 | **Outside clicks instead of a click shield.** While a keyboard-interactive surface (a panel) exists, the backend watches XInput2 raw button presses. A press outside every shell window calls back into `Application`, which closes the open panel. Desktop-role windows (wallpaper) count as outside. | The Wayland click shield draws with an shm buffer and layer-shell. On X11 the raw events see clicks on other applications directly. Difference: the click also reaches the window that was clicked. |
| D13 | **Workspaces from root properties** (`X11WorkspaceBackend`), installed into `WaylandWorkspaces` as a foreign backend. VXWM builds with `_VXWM_MON_<x>_<y>` get per-monitor tags and switch through `_VXWM_CMD`; other EWMH WMs get global desktops. | Event-driven via PropertyNotify. Notifies only on real changes, because VXWM rewrites its properties about twice a second. |

Backend selection (`Application`): `NOCTALIA_BACKEND=x11|wayland` forces one. Otherwise X11 is used when
`XDG_SESSION_TYPE=x11`, or when `WAYLAND_DISPLAY` is unset and `DISPLAY` is set. The main loop skips its Wayland
steps when no compositor is connected; the X11 connection is a normal poll source.

### Layers on X11

| Layer-shell | X11 role | Window |
| --- | --- | --- |
| Background, Bottom | Desktop | override-redirect, `_NET_WM_STATE_BELOW` |
| Top with exclusive zone | Dock | managed, `_NET_WM_WINDOW_TYPE_DOCK` + strut (VXWM shows docks without tiling them) |
| Top without, Overlay | Overlay | override-redirect, `_NET_WM_STATE_ABOVE` |

The role is fixed when the window is created. Later `setLayer()` calls switch only between override-redirect roles.

## 3. Running it

```sh
export LD_LIBRARY_PATH=$HOME/src/noctalia-x11-deps/prefix/lib   # only with the private dependency prefix
NOCTALIA_BACKEND=x11 ~/src/noctalia-shell/build/noctalia
```

Running it next to another shell (DSS on the test machine) causes conflicts. That shell owns
`org.freedesktop.Notifications` and `org.kde.StatusNotifierWatcher` on the session bus, and its bar overlaps
Noctalia's. For the tests in section 4, Noctalia ran with:

- a private D-Bus session (`dbus-run-session --config-file=` a config without service directories, so nothing
  such as gnome-keyring or dconf gets activated);
- config, state, cache and data directories in a scratch folder;
- SIGINT sent to Noctalia itself, followed by a check that it exits.

`timeout` around `dbus-run-session` does **not** forward the signal: the first test runs left a stray instance
running, which made every later start fail with "noctalia is already running".

## 4. Test results

Test machine as in PHASE2.md: VXWM + picom on NVIDIA, HDMI-1 1920x1080 at 240 Hz (primary), HDMI-0 1080x1920 at
60 Hz. Unit tests: 214/214 (the known timing flake `template_hook_async` failed once under 8 parallel processes and
passed 3/3 alone).

| Check | Result |
| --- | --- |
| Shell starts on X11, wallpaper and bar on both monitors | ✅ window captures (`import -window`) show the default bar with clock, media, notifications, clipboard, network, volume |
| Bar input | ✅ XInput2 enter/motion/button events reach the bar; a click on the clock runs `panel-toggle control-center calendar` |
| Workspaces | ✅ tags 1-7 on both bars with the right one active; clicking 2 on the landscape bar switched that monitor to tag 2 (`_VXWM_MON_1080_420` selected mask 1 → 2) |
| Launcher | ✅ opens from the bar, shows apps with icons, typing "term" filters the list, Escape closes it, a click on another window closes it |
| Control center | ✅ opens attached below the bar (calendar tab) |
| Setup wizard (first run) | ✅ renders and works as a panel |
| OSD, toast | ✅ `noctalia msg brightness-osd 60`; `notify-send` → toast |
| Clean shutdown | ✅ exits 0.25 s after SIGINT |

## 5. Measurements (full shell, idle, 30 s without input)

| | |
| --- | --- |
| CPU | 30 ms in 30 s (0.1 % of one core); Noctalia's idle profiler reports 10 ms per 10 s |
| Main loop wakeups | about 5 per second, all from `LockKeysPollSource`, which reads the keyboard LEDs every 200 ms whenever the lock-key OSD or widget is enabled (the default). This is upstream behaviour, identical on Wayland. |
| Memory | RSS 263 MB, PSS 216 MB, private dirty 122 MB, 25 threads |

The memory figure covers the whole shell (D-Bus services, plugin runtime, icon and font caches, the launcher's
app index), not just the X11 backend. The probe alone was 93 MB. About 20 MB of it is Mesa's EGL driver, which
glvnd loads next to NVIDIA's (see PHASE2.md, section 5).

## 6. Not on X11 yet

| Area | Why | Plan |
| --- | --- | --- |
| Window tracking: active window title, taskbar, dock running apps, window switcher, launcher window search | the toplevel model is keyed on Wayland foreign-toplevel handles that actions pass to protocol calls | an EWMH toplevel source behind `ForeignToplevels` (`_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`, `_NET_WM_NAME`, `WM_CLASS`, `_NET_WM_ICON`), activation/close via `_VXWM_CMD` or EWMH (Phase 5) |
| Popups: tooltips, context menus, tray menus, select dropdowns | built on `xdg_popup` | override-redirect popup windows (`X11SurfaceRole::Popup` exists) |
| Lock screen | `ext-session-lock-v1` | separate locker process with grabs (REPORT.md, section 7) |
| Idle behaviours | `ext-idle-notify` ("idle behaviors not registered") | XSync IDLETIME or MIT-SCREEN-SAVER |
| Clipboard history, auto-paste | data-control, virtual keyboard | XFixes selection watch, XTEST |
| Screenshots, color picker, annotation, overview capture | screencopy; these overlays still use the Wayland LayerSurface | MIT-SHM / Composite capture |
| Night light, output power | gamma control, output power protocols | RandR gamma, DPMS |
| `noctalia dmenu` | refuses without `WAYLAND_DISPLAY` | relax the check on X11 |
| Keyboard layout change notifications | X11Connection has no layout-change callback yet (the layout name is read correctly) | XKB state notify → `dispatchForeignKeyboardLayoutChange()` |
| Hiding the cursor, blur regions | no X11 equivalent wired | blank cursor; picom rules handle blur |
| Desktop widgets above the wallpaper | Background and Bottom layers both map to Desktop (stack-below) | stack Bottom-layer windows above the wallpaper |
