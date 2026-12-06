// SPDX-License-Identifier: MIT
#pragma once
#include <cstdio>
#include <string>

inline bool supports_counter_width(bool is_64bit) { return is_64bit; }

struct SummaryCounter {
 const char *name;
 bool cycles;
 bool present;
 double total;
};

inline std::string summary(const SummaryCounter *c, size_t count, double seconds) {
 std::string out;
 char buf[192];
 std::snprintf(buf, sizeof buf, "CNT_SUMMARY wall_s=%.6f", seconds);
 out += buf;
 double gpu = 0, pixels = 0, rd = 0, wr = 0;
 bool has_pixels = false, has_rd = false, has_wr = false;
 for (size_t i = 0; i < count; ++i) if (c[i].present) {
  std::string name(c[i].name);
  if (name == "gpu_active") gpu = c[i].total;
  if (name == "pixels") { pixels = c[i].total; has_pixels = true; }
  if (name == "bus_read_bytes") { rd = c[i].total; has_rd = true; }
  if (name == "bus_write_bytes") { wr = c[i].total; has_wr = true; }
 }
 for (size_t i = 0; i < count; ++i) if (c[i].present) {
  std::snprintf(buf, sizeof buf, " %s%s_per_s=%.3f", c[i].name, c[i].cycles ? "_cycles" : "",
                seconds > 0 ? c[i].total / seconds : 0);
  out += buf;
  if (c[i].cycles) {
   if (gpu > 0) std::snprintf(buf, sizeof buf, " %s_pct_of_gpu_active=%.3f", c[i].name, 100 * c[i].total / gpu);
   else std::snprintf(buf, sizeof buf, " %s_pct_of_gpu_active=unavailable", c[i].name);
   out += buf;
  }
 }
 if (has_pixels && has_rd && pixels > 0) std::snprintf(buf, sizeof buf, " bus_read_bytes_per_pixel=%.3f", rd / pixels);
 else std::snprintf(buf, sizeof buf, " bus_read_bytes_per_pixel=unavailable");
 out += buf;
 if (has_pixels && has_wr && pixels > 0) std::snprintf(buf, sizeof buf, " bus_write_bytes_per_pixel=%.3f", wr / pixels);
 else std::snprintf(buf, sizeof buf, " bus_write_bytes_per_pixel=unavailable");
 out += buf;
 return out;
}
