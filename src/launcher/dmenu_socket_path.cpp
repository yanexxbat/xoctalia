#include "launcher/dmenu_socket_path.h"

#include "core/session_display.h"

#include <cstdlib>

namespace noctalia::launcher {

  DmenuSocketPathResult resolveDmenuSocketPath() {
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime == nullptr || runtime[0] == '\0') {
      return {.path = {}, .error = "XDG_RUNTIME_DIR is not set"};
    }

    const std::string display = sessionDisplayName(/*required=*/true);
    if (display.empty()) {
      return {.path = {}, .error = "neither WAYLAND_DISPLAY nor DISPLAY is set"};
    }

    return {.path = std::string(runtime) + "/noctalia-dmenu-" + display + ".sock", .error = {}};
  }

} // namespace noctalia::launcher
