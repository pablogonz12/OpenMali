#!/usr/bin/env python3
import importlib.machinery
from pathlib import Path

path = Path(__file__).resolve().with_name("smoke-parser-snapshot.py")
smoke = importlib.machinery.SourceFileLoader("smoke_gpuclk", str(path)).load_module()
text = """# clock_source=MaliGPUActiveCy (active cycles, not GPU clock)
CNT_MISSING mcu_active
CNT 500000000 gpu_active=500000
500.000 500000 500000000 1.000
CNT_SUMMARY wall_s=0.500000 gpu_active_pct_of_gpu_active=100.000
# summary count=1 min_mhz=1.000 median_mhz=1.000 p90_mhz=1.000 max_mhz=1.000 idle_share=0.000000
"""
result = smoke.parse_output(text, 0)
assert result["count"] > 0 and result["error"] is None, result
assert smoke.parse_output("", 0)["error"]
assert smoke.parse_output(text, 1)["error"]
print("smoke parser OK")
