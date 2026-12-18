#include "MangaSeries.h"

#include <cstdio>

namespace mangaseries {
namespace {

constexpr std::string_view kMatcha = ".matcha";

char fold(const char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool endsWithMatcha(const std::string_view path) {
  if (path.size() <= kMatcha.size()) return false;
  const std::string_view tail = path.substr(path.size() - kMatcha.size());
  for (size_t i = 0; i < kMatcha.size(); i++) {
    if (fold(tail[i]) != kMatcha[i]) return false;
  }
  return true;
}

std::string_view trimSlash(std::string_view path) {
  while (path.size() > 1 && path.back() == '/') path.remove_suffix(1);
  return path;
}

std::string_view lastSegment(const std::string_view path) {
  const size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

}  // namespace

bool isVolumePath(std::string_view path) {
  path = trimSlash(path);
  if (endsWithMatcha(path)) return true;
  const std::string_view name = lastSegment(path);
  return !name.empty() && name.find('.') == std::string_view::npos;
}

std::string_view seriesFolder(std::string_view path) {
  path = trimSlash(path);
  if (!isVolumePath(path)) return {};
  const size_t slash = path.rfind('/');
  if (slash == std::string_view::npos || slash == 0) return {};
  const std::string_view folder = path.substr(0, slash);
  // Two folder levels: the series folder must itself sit inside a folder.
  const size_t parent = folder.rfind('/');
  if (parent == std::string_view::npos || parent == 0) return {};
  return folder;
}

uint32_t seriesKey(const std::string_view path) {
  const std::string_view folder = seriesFolder(path);
  if (folder.empty()) return 0;
  uint32_t h = 2166136261u;
  for (const char c : folder) {
    h ^= static_cast<uint8_t>(fold(c));
    h *= 16777619u;
  }
  return h == 0 ? 1 : h;
}

std::string_view seriesName(const std::string_view path) { return lastSegment(seriesFolder(path)); }

std::string_view volumeName(std::string_view path) {
  path = trimSlash(path);
  std::string_view name = lastSegment(path);
  if (endsWithMatcha(name)) name.remove_suffix(kMatcha.size());
  return name;
}

uint32_t volumeNumber(const std::string_view path) {
  const std::string_view name = volumeName(path);
  size_t end = name.size();
  while (end > 0 && (name[end - 1] < '0' || name[end - 1] > '9')) end--;
  if (end == 0) return UINT32_MAX;
  size_t begin = end;
  while (begin > 0 && name[begin - 1] >= '0' && name[begin - 1] <= '9') begin--;
  uint64_t value = 0;
  for (size_t i = begin; i < end; i++) {
    value = value * 10 + static_cast<uint64_t>(name[i] - '0');
    if (value >= UINT32_MAX) return UINT32_MAX - 1;
  }
  return static_cast<uint32_t>(value);
}

std::string cachePath(const uint32_t key) {
  char buf[40];
  snprintf(buf, sizeof(buf), "/.crosspoint/series_%08lx", static_cast<unsigned long>(key));
  return buf;
}

}  // namespace mangaseries
