#pragma once

#include <functional>

struct xdg_popup;
struct zwlr_layer_surface_v1;

// Gives a parentless xdg_popup its parent, for parent roles that xdg_surface.get_popup cannot name
// (a desktop-shell surface whose protocol has its own get_popup request). The owner of that role
// supplies it; PopupSurface::initialize() calls it once, after creating the popup and before the
// popup's first commit.
using PopupParentAttach = std::function<void(xdg_popup*)>;

// The attach function for a layer-shell parent (LayerShell::popupAttach()). A named type rather than a lambda so a
// popup implementation without xdg_popup (X11) can read the parent back with PopupParentAttach::target<>().
// operator() is defined by the shell, next to the layer-shell protocol code.
struct LayerSurfacePopupAttach {
  zwlr_layer_surface_v1* layerSurface = nullptr;
  void operator()(xdg_popup* popup) const;
};
