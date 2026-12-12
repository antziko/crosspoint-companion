#pragma once

#include <cstdint>

// User calibration of the bezel clearances the board profile carries
// (BoardConfig::ACTIVE.viewableInsets and its corner radii). Values are in the
// panel-native portrait frame; the renderer rotates them. Kept in NVS, so it stays
// with the device rather than the SD card.
namespace screencal {

struct Values {
  uint8_t top = 0;
  uint8_t right = 0;
  uint8_t bottom = 0;
  uint8_t left = 0;
  uint8_t corner = 0;        // top rounded-corner radius chrome keeps clear of
  uint8_t bottomCorner = 0;  // bottom rounded-corner radius
  bool operator==(const Values& o) const {
    return top == o.top && right == o.right && bottom == o.bottom && left == o.left && corner == o.corner &&
           bottomCorner == o.bottomCorner;
  }
  bool operator!=(const Values& o) const { return !(*this == o); }
};

constexpr uint8_t MAX_EDGE = 48;
constexpr uint8_t MAX_CORNER = 96;

// The board profile's own values, as built into the firmware.
Values boardDefaults();
// The values in effect now.
Values current();
// Writes the values into the active board profile (memory only).
void apply(const Values& values);
// Persists the values; false when NVS refused the write.
bool save(const Values& values);
// Boot: applies a saved calibration, if there is a valid one.
void loadAndApply();

}  // namespace screencal
