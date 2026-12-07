#pragma once

// A surface-local rectangle in logical pixels, used for input, opaque and blur regions.
struct InputRect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;

  bool operator==(const InputRect&) const = default;
};
