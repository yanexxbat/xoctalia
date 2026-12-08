# Xoctalia (Noctalia on X11): installation

The executable is `xoctalia`; a `noctalia` link is installed too, because Noctalia plugins and scripts call
`noctalia msg ...`. Config and state live in `~/.config/xoctalia` and `~/.local/state/xoctalia`. Coming from Noctalia,
move `~/.config/noctalia`, `~/.local/state/noctalia`, `~/.local/share/noctalia` and `~/.cache/noctalia` to the
`xoctalia` names.

The X11 backend lets the whole shell (bar, dock, launcher, panels, notifications, OSD, wallpaper, desktop widgets,
lock screen, screenshots, window switcher) run under an EWMH X11 window manager. It is developed and tested on vxwm
with picom on NVIDIA, Gentoo/OpenRC. Status and limits: [PHASE3.md](PHASE3.md).

## Requirements

- A current Xorg with RandR, XKB and XInput 2. XFixes, XSync, XTEST and DPMS are used when present (clipboard
  ownership and the cursor in screenshots, idle behaviors, auto-paste, screen power); without them those features
  are off and the log says so.
- An EWMH window manager: `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`, `_NET_CURRENT_DESKTOP`/`_NET_NUMBER_OF_DESKTOPS`.
  Workspaces, taskbar, dock, active-window title and the window switcher read these.
- A compositing manager (picom) for translucency, rounded panels and blur. Without one the shell still works, with
  opaque surfaces.
- OpenGL ES 2 through EGL (Mesa or the NVIDIA driver, via libglvnd).
- D-Bus session bus and elogind or systemd-logind (power actions, lock before suspend).

## Gentoo

The ebuild is in `packaging/gentoo/` of this repository (a minimal overlay, repo name `xoctalia-local`).

1. Register the overlay (as root):

   ```sh
   mkdir -p /var/db/repos/xoctalia-local
   cp -r packaging/gentoo/* /var/db/repos/xoctalia-local/
   cat > /etc/portage/repos.conf/xoctalia-local.conf <<'CONF'
   [xoctalia-local]
   location = /var/db/repos/xoctalia-local
   auto-sync = no
   CONF
   ```

2. Keywords. The ebuild is live (`9999`), and `dev-cpp/sdbus-c++` is `~amd64`:

   ```sh
   echo 'gui-apps/xoctalia **' >> /etc/portage/package.accept_keywords/xoctalia
   echo 'dev-cpp/sdbus-c++ ~amd64'   >> /etc/portage/package.accept_keywords/xoctalia
   ```

3. Building from a local checkout instead of GitHub (the X11 port is not upstream yet). git-r3 reads these overrides
   from the package environment; the portage user must be able to read the checkout:

   ```sh
   cat > /etc/portage/env/xoctalia-local-git.conf <<'CONF'
   EGIT_OVERRIDE_REPO_YANEXXBAT_XOCTALIA="file:///home/USER/src/xoctalia"
   EGIT_OVERRIDE_BRANCH_YANEXXBAT_XOCTALIA="main"
   CONF
   echo 'gui-apps/xoctalia xoctalia-local-git.conf' >> /etc/portage/package.env
   ```

   Only committed changes are built: git-r3 clones the repository, it does not copy the working tree.

4. Install:

   ```sh
   emerge -av gui-apps/xoctalia
   ```

   USE flags: `X` (default on) builds the X11 backend and `noctalia-x11-lock-guard`; `jemalloc`; `test`.

Pulled in from the Gentoo tree besides common desktop libraries: `dev-cpp/nlohmann_json`, `dev-libs/libsodium`,
`dev-cpp/sdbus-c++` (with `elogind` on OpenRC), `sci-libs/libqalculate`.

## Other distributions, or without root

```sh
meson setup build -Dx11=enabled -Dbuildtype=release --prefix="$HOME/.local"
ninja -C build
ninja -C build install
```

Dependencies are those in the ebuild's `COMMON_DEPEND` (pkg-config names in `meson.build` and `lib/meson.build`).
The PAM helper and the lock guard are installed to `<prefix>/libexec/noctalia/`; the shell finds them there, or next
to its own executable. The PAM service is `login` (`-Dpam_service=...`).

## Starting it from the X session

The shell picks the X11 backend when `XDG_SESSION_TYPE=x11`, or when `DISPLAY` is set and `WAYLAND_DISPLAY` is not.
`NOCTALIA_BACKEND=x11` forces it.

Start it once the window manager and picom are up. When the session script ends by running the WM, start the shell
in the background shortly before, with a small delay:

```sh
# ~/.xinitrc or the WM's session script
picom &
(sleep 1; exec xoctalia >"$HOME/.cache/xoctalia.log" 2>&1) &
exec vxwm
```

Things the shell replaces, so do not run them as well:

| Remove | Because |
| --- | --- |
| a bar (polybar, ...) and a notification daemon (dunst) | the shell owns `org.freedesktop.Notifications` |
| `xss-lock` + `xset s ...` + a separate locker | `[idle]` and `[lockscreen]` lock and blank the screen; `lock_before_suspend` locks via logind |
| a wallpaper setter | only if the shell's wallpaper is enabled |
| another shell on the same session bus (DSS/Quickshell) | both would claim the notification and tray names |

Keybindings stay in the window manager: bind keys to `xoctalia msg ...`, for example

```text
Super+Space   xoctalia msg panel-toggle launcher
Alt+Tab       xoctalia msg window-switcher
Super+L       xoctalia msg session lock
Print         xoctalia msg screenshot-region
Super+V       xoctalia msg panel-toggle clipboard
```

## Configuration

`~/.config/xoctalia/*.toml`, the same as on Wayland. [example-config.toml](example-config.toml) is a starting point
with comments on what differs under X11. Settings changed in the GUI land in `~/.local/state/xoctalia/settings.toml`
and take priority over the files.

## Lock screen security on X11

X11 has no session-lock protocol. The lock is as strong as an X locker (i3lock, xsecurelock):

- full-screen override-redirect windows on every monitor, re-raised over anything that maps;
- exclusive keyboard and pointer grabs, so window manager shortcuts do not fire; if another client holds a grab,
  locking fails visibly instead of pretending;
- `noctalia-x11-lock-guard`, a separate process: if the shell crashes or is killed while locked, it covers the
  screens and asks for the password itself.

What no X client can prevent: switching to a text console and killing the X server. Disable both if that matters:

```text
# /etc/X11/xorg.conf.d/90-lock.conf
Section "ServerFlags"
    Option "DontVTSwitch" "true"
    Option "DontZap"      "true"
EndSection
```

## Troubleshooting

- `xoctalia msg status` answers when the shell is running; the log is wherever stdout went.
- No blur or transparency: check that picom runs (`_NET_WM_CM_S0` has an owner).
- Panels behind fullscreen windows: the shell re-raises its overlays when another top-level window maps or restacks.
  A WM that stacks its own frames above override-redirect windows would defeat that; report it.
- Window switcher shows icons instead of previews: windows on hidden workspaces are unmapped by most WMs and cannot be
  read; visible windows are captured.
