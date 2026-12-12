// SPDX-License-Identifier: MIT
#include "summary.hpp"
#include <cassert>

int main() {
 assert(supports_counter_width(true));
 assert(!supports_counter_width(false));
 SummaryCounter c[] = {{"gpu_active",true,true,1000}, {"pixels",false,true,200},
  {"bus_read_bytes",false,true,600}, {"bus_write_bytes",false,true,800},
  {"bus_write_stall",true,true,250}, {"fragment_threads",false,true,1000},
  {"missing",false,false,9}};
 auto s = summary(c, 7, 2);
 assert(s.find("pixels_per_s=100.000") != std::string::npos);
 assert(s.find("fragment_threads_per_s=500.000") != std::string::npos);
 assert(s.find("bus_read_bytes_per_pixel=3.000") != std::string::npos);
 assert(s.find("bus_write_bytes_per_pixel=4.000") != std::string::npos);
 assert(s.find("bus_write_stall_pct_of_gpu_active=25.000") != std::string::npos);
 assert(s.find("missing_per_s") == std::string::npos);
 c[1].total = 0; c[0].total = 0;
 s = summary(c, 7, 2);
 assert(s.find("bus_write_bytes_per_pixel=unavailable") != std::string::npos);
 assert(s.find("bus_write_stall_pct_of_gpu_active=unavailable") != std::string::npos);
 c[1].present = false;
 s = summary(c, 7, 2);
 assert(s.find("pixels_per_s") == std::string::npos);
 assert(s.find("bus_read_bytes_per_pixel=unavailable") != std::string::npos);
}
