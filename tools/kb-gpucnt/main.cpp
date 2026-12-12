// SPDX-License-Identifier: MIT
// GPU-global sampler. Clock-shaped output uses MaliGPUActiveCy, not clock cycles.
#include <hwcpipe/gpu.hpp>
#include <hwcpipe/sampler.hpp>
#include "summary.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <thread>
#include <vector>
#include <unistd.h>

struct Counter { const char *name; hwcpipe_counter id; bool cycles; bool present; double total; };
static Counter counters[] = {
 {"gpu_active", MaliGPUActiveCy, true, false, 0},
 {"fragment_active", MaliFragActiveCy, true, false, 0},
 {"tiler_active", MaliTilerActiveCy, true, false, 0},
 {"non_fragment_active", MaliNonFragActiveCy, true, false, 0},
 {"mcu_active", MaliCSFMCUActiveCy, true, false, 0},
 {"any_active", MaliAnyActiveCy, true, false, 0},
 {"any_queue_active", MaliGPUAnyQueueActiveCy, true, false, 0},
 {"fragment_queue_active", MaliFragQueueActiveCy, true, false, 0},
 {"non_fragment_queue_active", MaliNonFragQueueActiveCy, true, false, 0},
 {"compute_queue_active", MaliCompQueueActiveCy, true, false, 0},
 {"vertex_queue_active", MaliVertQueueActiveCy, true, false, 0},
 {"binning_queue_active", MaliBinningQueueActiveCy, true, false, 0},
 {"main_queue_active", MaliMainQueueActiveCy, true, false, 0},
 {"irq_active", MaliGPUIRQActiveCy, true, false, 0},
 {"pixels", MaliGPUPix, false, false, 0},
 {"tiles", MaliFragTile, false, false, 0},
 {"fragment_jobs", MaliFragQueueJob, false, false, 0},
 {"primitives", MaliGeomTotalPrim, false, false, 0},
 {"raster_fine_quads", MaliFragRastQd, false, false, 0},
 {"early_zs_tested_quads", MaliFragEZSTestQd, false, false, 0},
 {"early_zs_killed_quads", MaliFragEZSKillQd, false, false, 0},
 {"fpk_killed_quads", MaliFragFPKKillQd, false, false, 0},
 {"late_zs_tested_quads", MaliFragLZSTestQd, false, false, 0},
 {"late_zs_killed_quads", MaliFragLZSKillQd, false, false, 0},
 {"fragment_threads", MaliFragThread, false, false, 0},
 {"unchanged_tiles_killed", MaliFragTileKill, false, false, 0},
 {"bus_read_stall", MaliExtBusRdStallCy, true, false, 0},
 {"bus_write_stall", MaliExtBusWrStallCy, true, false, 0},
 {"bus_read_bytes", MaliExtBusRdBy, false, false, 0},
 {"bus_write_bytes", MaliExtBusWrBy, false, false, 0},
};
static void deadline(int) { const char s[] = "GPUCNT_ERROR deadline: timed out\n"; (void)!write(2,s,sizeof(s)-1); _exit(1); }
static int error(const char *step, const char *s) { std::fprintf(stderr,"GPUCNT_ERROR %s: %s\n",step,s); return 1; }
static bool number(const char *s, unsigned max, unsigned &out) {
 if (!*s || *s<'0' || *s>'9') return false;
 char *end; errno=0; unsigned long n=std::strtoul(s,&end,10);
 if(errno || *end || !n || n>max) return false;
 out=static_cast<unsigned>(n); return true;
}
int main(int argc,char **argv) {
 unsigned secs=20, interval=500;
 for(int i=1;i<argc;++i) {
  if(!std::strcmp(argv[i],"--help")) { std::puts("kb-gpucnt [--seconds N|--secs N] [--interval-ms M|--interval M]"); return 0; }
  if(i+1>=argc) return error("arguments","missing value");
  if(!std::strcmp(argv[i],"--secs") || !std::strcmp(argv[i],"--seconds")) { if(!number(argv[++i],86400,secs)) return error("arguments","invalid seconds"); }
  else if(!std::strcmp(argv[i],"--interval") || !std::strcmp(argv[i],"--interval-ms")) { if(!number(argv[++i],60000,interval)) return error("arguments","invalid interval"); }
  else return error("arguments","unknown option");
 }
 std::signal(SIGALRM,deadline); alarm(secs+5);
 auto gpu=hwcpipe::gpu(0); if(!gpu) return error("open /dev/mali0","GPU unavailable or permission denied");
 // The API provides no max counter increment rate, so no interval is proven
 // safe from overflow on 32-bit counters. Reject rather than report bad data.
 auto handle = hwcpipe::device::handle::create(uint32_t{0});
 if (!handle) return error("counter width", "cannot open device");
 std::error_code width_ec;
 auto instance = hwcpipe::device::instance::create(*handle, width_ec);
 if (width_ec || !instance) return error("counter width", "cannot query device");
 if (!supports_counter_width(instance->get_hwcnt_block_extents().values_type() ==
                             hwcpipe::device::hwcnt::sample_values_type::uint64))
  return error("counter width", "32-bit counters are unsupported: sampling may overflow");
 instance.reset(); handle.reset();
 auto cfg=hwcpipe::sampler_config(gpu);
 std::printf("# clock_source=MaliGPUActiveCy (active cycles, not GPU clock)\nCNT_MISSING ");
 const char *sep="";
 for(auto &c:counters) { auto ec=cfg.add_counter(c.id); c.present=!ec; if(ec) { std::printf("%s%s",sep,c.name); sep=","; } }
 std::puts("");
 if(!counters[0].present) return error("configure","GPU active cycle counter unavailable");
 auto sampler=hwcpipe::sampler<>(cfg); auto ec=sampler.start_sampling();
 if(ec) return error("start",ec.message().c_str());
 using clock=std::chrono::steady_clock;
 auto start=clock::now(), last=start; std::vector<double> values; unsigned idle=0;
 std::puts("# t_ms cycles_delta wall_delta_ns mhz");
 while(true) {
  auto now=clock::now(); auto end=start+std::chrono::seconds(secs); if(now>=end) break;
  auto target=std::min(last+std::chrono::milliseconds(interval),end); std::this_thread::sleep_until(target);
  ec=sampler.sample_now(); if(ec) return error("sample",ec.message().c_str());
  now=clock::now(); auto dt=std::chrono::duration_cast<std::chrono::nanoseconds>(now-last).count();
  auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(now-start).count();
  std::printf("CNT %lld",static_cast<long long>(elapsed)); double active=0;
  for(auto &c:counters) if(c.present) {
   hwcpipe::counter_sample sample; ec=sampler.get_counter_value(c.id,sample);
   if(ec) return error("counter",ec.message().c_str());
   double v=sample.type==hwcpipe::counter_sample::type::uint64 ? static_cast<double>(sample.value.uint64) : sample.value.float64;
   c.total+=v; if(c.id==MaliGPUActiveCy) active=v; std::printf(" %s=%.0f",c.name,v);
  }
  std::puts(""); double mhz=dt>0 ? active*1000.0/static_cast<double>(dt) : 0;
  values.push_back(mhz); idle+=mhz<0.001;
  std::printf("%.3f %.0f %lld %.3f\n",elapsed/1e6,active,static_cast<long long>(dt),mhz); std::fflush(stdout); last=now;
 }
 ec=sampler.stop_sampling(); if(ec) return error("stop",ec.message().c_str());
 double seconds=std::chrono::duration<double>(last-start).count();
 std::vector<SummaryCounter> totals;
 for (const auto &c : counters) totals.push_back({c.name, c.cycles, c.present, c.total});
 std::puts(summary(totals.data(), totals.size(), seconds).c_str());
 if(values.empty()) return error("summary","no samples");
 std::sort(values.begin(),values.end()); size_t n=values.size();
 double median=n%2?values[n/2]:(values[n/2-1]+values[n/2])/2;
 std::printf("# summary count=%zu min_mhz=%.3f median_mhz=%.3f p90_mhz=%.3f max_mhz=%.3f idle_share=%.6f\n",n,values.front(),median,values[(n*9+9)/10-1],values.back(),static_cast<double>(idle)/n);
 return 0;
}
