#include "shell/lockscreen/foreign_session_lock.h"

#include <utility>

namespace {

  ForeignSessionLockFactory& factory() {
    static ForeignSessionLockFactory instance;
    return instance;
  }

} // namespace

void setForeignSessionLockFactory(ForeignSessionLockFactory f) { factory() = std::move(f); }

bool foreignSessionLockAvailable() { return static_cast<bool>(factory()); }

std::unique_ptr<ForeignSessionLock> createForeignSessionLock(ForeignSessionLock::Events events) {
  if (!factory()) {
    return nullptr;
  }
  return factory()(std::move(events));
}
