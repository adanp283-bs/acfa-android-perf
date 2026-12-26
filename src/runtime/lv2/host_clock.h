#pragma once
#include <ctime>

namespace rt::lv2 {
// Offsets in minutes east of UTC. Derive daylight saving from the zone
// database, including regions whose summer shift is only half an hour.
struct ZoneOffset { int standard, daylight; };
inline ZoneOffset host_zone() {
  const time_t now = time(nullptr);
  tm local{};
  if (!localtime_r(&now, &local)) return {};
  const int offset = int(local.tm_gmtoff / 60);
  if (local.tm_isdst > 0) {
    for (int months = 1; months <= 12; ++months) {
      time_t sample = now - time_t(months) * 30 * 86400;
      tm other{};
      if (localtime_r(&sample, &other) && other.tm_isdst == 0) {
        const int standard = int(other.tm_gmtoff / 60);
        return {standard, offset - standard};
      }
    }
  }
  return {offset, 0};
}
}  // namespace rt::lv2
