#include "app/shell_identity.h"
#include "app/shell_library.h"

// Linked whole into every test of shell code: configures the shared UI library exactly as the
// shell's main() does, before main() runs.
namespace {

  const bool kConfigured = [] {
    // Die Testdaten legen ihre Ordner unter dem Upstream-Namen "noctalia" an; xoctalia ändert nur den Shell-Namen.
    ApplicationIdentity identity = shellApplicationIdentity();
    identity.name = "noctalia";
    setApplicationIdentity(identity);
    configureSharedLibrary();
    return true;
  }();

} // namespace
