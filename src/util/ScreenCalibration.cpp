#include "ScreenCalibration.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <nvs.h>

#include <algorithm>
#include <cstddef>

namespace screencal {
namespace {
constexpr const char* NAMESPACE = "cp-screen-cal";
constexpr const char* KEY = "bounds";
constexpr uint8_t RECORD_VERSION = 2;
// 'S' 'C' version top right bottom left corner bottomCorner checksum. Version 1 had no
// bottomCorner (9 bytes): the bottom radius then moved with the top by the board's offset.
constexpr size_t RECORD_SIZE = 10;
constexpr size_t RECORD_V1_SIZE = 9;

struct BoardValues {
  Values values;
  uint8_t bottomCornerRadius = 0;
};

// Captured before the first apply() overwrites the profile.
const BoardValues& board() {
  static const BoardValues captured = [] {
    const auto& p = BoardConfig::ACTIVE;
    BoardValues b;
    b.values = {p.viewableInsets.top,  p.viewableInsets.right, p.viewableInsets.bottom,
                p.viewableInsets.left, p.cornerRadius,         p.bottomCornerRadius != 0 ? p.bottomCornerRadius
                                                                                         : p.cornerRadius};
    b.bottomCornerRadius = p.bottomCornerRadius;
    return b;
  }();
  return captured;
}

bool valid(const Values& v) {
  return v.top <= MAX_EDGE && v.right <= MAX_EDGE && v.bottom <= MAX_EDGE && v.left <= MAX_EDGE &&
         v.corner <= MAX_CORNER && v.bottomCorner <= MAX_CORNER;
}

void encode(const Values& v, uint8_t (&record)[RECORD_SIZE]) {
  record[0] = 'S';
  record[1] = 'C';
  record[2] = RECORD_VERSION;
  record[3] = v.top;
  record[4] = v.right;
  record[5] = v.bottom;
  record[6] = v.left;
  record[7] = v.corner;
  record[8] = v.bottomCorner;
  record[9] = 0;
  for (size_t i = 0; i < RECORD_SIZE - 1; ++i) record[9] ^= record[i];
}

bool decode(const uint8_t* record, const size_t size, Values& out) {
  uint8_t checksum = 0;
  for (size_t i = 0; i < size; ++i) checksum ^= record[i];
  if (record[0] != 'S' || record[1] != 'C' || checksum != 0) return false;
  if (record[2] == RECORD_VERSION && size == RECORD_SIZE) {
    out = {record[3], record[4], record[5], record[6], record[7], record[8]};
  } else if (record[2] == 1 && size == RECORD_V1_SIZE) {
    const BoardValues& b = board();
    const int bottom = static_cast<int>(b.values.bottomCorner) + record[7] - b.values.corner;
    out = {record[3], record[4], record[5], record[6], record[7], static_cast<uint8_t>(std::clamp(bottom, 0, 255))};
  } else {
    return false;
  }
  return valid(out);
}
}  // namespace

Values boardDefaults() { return board().values; }

Values current() {
  const auto& p = BoardConfig::ACTIVE;
  return {p.viewableInsets.top,
          p.viewableInsets.right,
          p.viewableInsets.bottom,
          p.viewableInsets.left,
          p.cornerRadius,
          p.bottomCornerRadius != 0 ? p.bottomCornerRadius : p.cornerRadius};
}

void apply(const Values& v) {
  if (!valid(v)) return;
  board();  // capture before overwriting
  auto& p = BoardConfig::ACTIVE;
  p.viewableInsets = {v.top, v.right, v.bottom, v.left};
  p.cornerRadius = v.corner;
  // 0 means "same as cornerRadius" to the themes, so a square bottom needs a square top too.
  p.bottomCornerRadius = v.bottomCorner;
}

bool save(const Values& v) {
  if (!valid(v)) {
    LOG_ERR("CAL", "Refusing invalid calibration");
    return false;
  }
  uint8_t record[RECORD_SIZE];
  encode(v, record);
  nvs_handle_t handle;
  esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    LOG_ERR("CAL", "Could not open calibration for write: %d", err);
    return false;
  }
  // The board's own values need no record: erasing keeps a later firmware's defaults in effect.
  if (v == boardDefaults()) {
    err = nvs_erase_key(handle, KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
  } else {
    err = nvs_set_blob(handle, KEY, record, sizeof(record));
  }
  if (err == ESP_OK) err = nvs_commit(handle);
  nvs_close(handle);
  if (err != ESP_OK) LOG_ERR("CAL", "Could not save calibration: %d", err);
  return err == ESP_OK;
}

void loadAndApply() {
  board();  // capture the profile's values first
  nvs_handle_t handle;
  if (nvs_open(NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return;  // never saved
  uint8_t record[RECORD_SIZE];
  size_t size = sizeof(record);
  const esp_err_t err = nvs_get_blob(handle, KEY, record, &size);
  nvs_close(handle);
  if (err == ESP_ERR_NVS_NOT_FOUND) return;
  Values v;
  if (err != ESP_OK || !decode(record, size, v)) {
    LOG_ERR("CAL", "Invalid calibration record (%d); using board values", err);
    return;
  }
  apply(v);
  LOG_INF("CAL", "Screen calibration %u/%u/%u/%u corner %u/%u", v.top, v.right, v.bottom, v.left, v.corner,
          v.bottomCorner);
}

}  // namespace screencal
