#include "shell/surface/shell_layer_surface.h"

#include "shell/wayland/layer_surface.h"
#include "wayland/wayland_connection.h"

#include <utility>

namespace {

  ForeignLayerSurfaceFactory& foreignFactory() {
    static ForeignLayerSurfaceFactory factory;
    return factory;
  }

} // namespace

std::unique_ptr<ShellLayerSurface> createShellLayerSurface(WaylandConnection& wayland, LayerSurfaceConfig config) {
  if (!wayland.isConnected() && foreignFactory()) {
    return foreignFactory()(std::move(config));
  }
  return std::make_unique<LayerSurface>(wayland, std::move(config));
}

void setForeignLayerSurfaceFactory(ForeignLayerSurfaceFactory factory) { foreignFactory() = std::move(factory); }
