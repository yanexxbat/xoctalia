#include "app/shell_identity.h"

// Linked whole into every test executable: library code reads the application identity, which the
// shell sets in main() and the tests set here before main() runs.
namespace {

  const bool kIdentitySet = [] {
    // Die Testdaten legen ihre Ordner unter dem Upstream-Namen "noctalia" an; xoctalia ändert nur den Shell-Namen.
    ApplicationIdentity identity = shellApplicationIdentity();
    identity.name = "noctalia";
    setApplicationIdentity(identity);
    return true;
  }();

} // namespace
