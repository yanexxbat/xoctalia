#include "core/deferred_call.h"
#include "tests/test_check.h"
#include "x11/x11_connection.h"

#include <array>

namespace {

  int changes = 0;

  void drain() {
    for (auto& fn : DeferredCall::takePending()) {
      fn();
    }
  }

} // namespace

int main() {
  X11Connection x11; // bookkeeping only, never connected
  x11.setReservationsChangedCallback([] { ++changes; });
  using Edges = std::array<std::int32_t, 4>;

  // Two docks on one monitor stack; another monitor is unaffected.
  x11.setReservation(10, 1, {32, 0, 0, 0});
  x11.setReservation(11, 1, {20, 0, 0, 40});
  x11.setReservation(12, 2, {0, 0, 50, 0});
  TEST_CHECK(x11.reservedEdges(1) == Edges{52, 0, 0, 40});
  TEST_CHECK(x11.reservedEdges(2) == Edges{0, 0, 50, 0});
  TEST_CHECK(x11.reservedEdges(3) == Edges{});

  // One callback per burst.
  drain();
  TEST_CHECK(changes == 1);

  // Unchanged values and clearing something never set do not notify.
  x11.setReservation(10, 1, {32, 0, 0, 0});
  x11.setReservation(99, 1, {});
  drain();
  TEST_CHECK(changes == 1);

  // Clearing and unregistering a window drop its share and notify.
  x11.setReservation(11, 1, {});
  TEST_CHECK(x11.reservedEdges(1) == Edges{32, 0, 0, 0});
  x11.unregisterWindow(10);
  TEST_CHECK(x11.reservedEdges(1) == Edges{});
  drain();
  TEST_CHECK(changes == 2);

  // A dock that moves monitors leaves the old one.
  x11.setReservation(12, 1, {0, 0, 50, 0});
  TEST_CHECK(x11.reservedEdges(2) == Edges{});
  TEST_CHECK(x11.reservedEdges(1) == Edges{0, 0, 50, 0});
  return 0;
}
