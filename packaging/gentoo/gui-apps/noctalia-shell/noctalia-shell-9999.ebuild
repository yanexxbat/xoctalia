# Copyright 2026
# Distributed under the terms of the MIT License

EAPI=8

inherit git-r3 meson xdg

DESCRIPTION="Noctalia desktop shell (bar, dock, launcher, panels, lock screen), Wayland and X11"
HOMEPAGE="https://github.com/noctalia-dev/noctalia-shell"
# The X11 port lives on the x11-port branch. For a local checkout, set in /etc/portage/env (see INSTALL.md):
#   EGIT_OVERRIDE_REPO_NOCTALIA_DEV_NOCTALIA_SHELL="file:///path/to/noctalia-shell"
#   EGIT_OVERRIDE_BRANCH_NOCTALIA_DEV_NOCTALIA_SHELL="x11-port"
EGIT_REPO_URI="https://github.com/noctalia-dev/noctalia-shell.git"
EGIT_BRANCH="x11-port"

LICENSE="MIT"
SLOT="0"
IUSE="+X jemalloc test"
RESTRICT="!test? ( test )"

# libwayland-client is linked even for X11-only use: the shell keeps an unconnected Wayland connection as its model.
COMMON_DEPEND="
	app-crypt/libsecret
	dev-cpp/nlohmann_json
	dev-cpp/sdbus-c++
	dev-cpp/tomlplusplus
	dev-libs/glib:2
	dev-libs/libical:=
	dev-libs/libsodium:=
	dev-libs/libxml2:=
	dev-libs/md4c
	dev-libs/wayland
	gnome-base/librsvg:2
	media-libs/fontconfig
	media-libs/freetype
	media-libs/harfbuzz:=
	media-libs/libepoxy
	media-libs/libglvnd
	media-libs/libjxl:=
	media-libs/libsndfile
	media-libs/libwebp:=
	media-video/pipewire:=
	media-video/wireplumber:0/0.5
	net-misc/curl
	sci-libs/libqalculate:=
	sys-auth/polkit
	sys-libs/pam
	x11-libs/cairo
	x11-libs/libxkbcommon
	x11-libs/pango
	jemalloc? ( dev-libs/jemalloc:= )
	X? (
		x11-libs/libX11
		x11-libs/libxcb:=
		x11-libs/libxkbcommon[X]
		x11-libs/xcb-util-cursor
		x11-libs/xcb-util-wm
	)
"
DEPEND="${COMMON_DEPEND}"
RDEPEND="${COMMON_DEPEND}"
BDEPEND="
	dev-libs/wayland-protocols
	dev-util/wayland-scanner
	virtual/pkgconfig
	test? ( dev-libs/wayland )
"

src_configure() {
	local emesonargs=(
		$(meson_feature X x11)
		$(meson_feature jemalloc)
		$(meson_feature test tests)
		-Dnative_optimizations=false
		-Dsystem_libraries=false
	)
	meson_src_configure
}

pkg_postinst() {
	xdg_pkg_postinst
	if use X; then
		elog "On X11 (an EWMH window manager such as vxwm, dwm, i3 or bspwm), start 'noctalia' from the session"
		elog "script after the window manager. A compositing manager (picom) is needed for translucency and blur."
		elog "The lock screen is an X11 locker: also set DontVTSwitch and DontZap in xorg.conf ServerFlags"
		elog "if a locked session must not be escapable via Ctrl+Alt+Fn or Ctrl+Alt+Backspace."
		elog "See /usr/share/doc/${PF}/INSTALL.md*"
	fi
}

src_install() {
	meson_src_install
	dodoc docs/x11-port/INSTALL.md
}
