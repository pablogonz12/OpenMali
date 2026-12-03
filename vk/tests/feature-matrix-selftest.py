#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Small, synthetic regression tests independent of local Vulkan installations."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

checker = Path(__file__).resolve().parents[2] / "tools/feature-matrix/feature_matrix.py"

with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    local_checker = tmp / checker.name
    shutil.copyfile(checker, local_checker)
    data = tmp / "data"
    data.mkdir()
    ident = {"deviceName": "fake", "vendorID": 5045, "deviceID": 10,
             "driverName": "mali-own", "apiVersion": "1.3"}
    core = {"robustBufferAccess": True, "geometryShader": False}
    shader = {"shaderExpectAssume": True}
    layouts = {"unifiedImageLayouts": True}
    base = {"extensions": ["VK_KHR_shader_expect_assume", "VK_KHR_unified_image_layouts"],
            "features": {**core, **shader, **layouts},
            "formats": {"VK_FORMAT_TEST": ["SAMPLED_IMAGE"]},
            "id": ident}
    structs = {"VkPhysicalDeviceFeatures": core,
               "VkPhysicalDeviceShaderExpectAssumeFeaturesKHR": shader,
               "VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR": layouts}
    probe = {"capabilities": {"device": {
        "extensions": dict.fromkeys(base["extensions"], 1),
        "features": structs,
        "formats": {"VK_FORMAT_TEST": {"properties": {"optimalTilingFeatures":
                    ["VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT"]}}},
        "properties": {"properties": dict(ident)}}}}
    (data / "ours-v10.json").write_text(json.dumps(base), encoding="utf-8")
    capture = tmp / "probe.json"
    strict = "--require-complete-features"

    def check(expected, message, *options):
        capture.write_text(json.dumps(probe), encoding="utf-8")
        result = subprocess.run([sys.executable, "-I", str(local_checker), "check", "--gpu", "v10",
                                 "--vulkaninfo", str(capture), *options], capture_output=True, text=True)
        assert result.returncode == expected and message in result.stdout, (result.stdout, result.stderr)
        return result.stdout

    check(0, "complete pass; verified 2 extensions, 3/3 baseline feature bits", strict)
    props = probe["capabilities"]["device"]["properties"]["properties"]
    props["driverName"] = "different-icd"
    check(1, "wrong probe driverName")
    props["driverName"] = ident["driverName"]
    props["deviceID"] = 11
    check(1, "wrong probe deviceID")
    props["deviceID"] = ident["deviceID"]
    del props["driverName"]
    check(1, "incomplete probe")
    props["driverName"] = ident["driverName"]
    props["driverVersion"] = 42
    check(0, "complete pass")  # a driver version change is not an identity change
    shader["shaderExpectAssume"] = False
    check(1, "feature shaderExpectAssume")  # explicit false is a regression even in compatibility mode
    check(1, "feature shaderExpectAssume", strict)
    shader["shaderExpectAssume"] = True
    del core["robustBufferAccess"]
    out = check(1, "unreported baseline features: robustBufferAccess")
    assert "no longer advertises" not in out, out
    core["robustBufferAccess"] = True

    del structs["VkPhysicalDeviceShaderExpectAssumeFeaturesKHR"]
    del structs["VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR"]
    out = check(1, "incomplete feature coverage; unreported baseline features: shaderExpectAssume, unifiedImageLayouts",
                strict)
    assert "no longer advertises" not in out, out
    out = check(0, "compatibility pass (incomplete feature coverage); verified 2 extensions, 1/3 baseline feature bits")
    assert "unreported baseline features: shaderExpectAssume, unifiedImageLayouts" in out, out
    assert "complete pass" not in out, out
    structs["VkPhysicalDeviceVulkan14Features"] = {"pushDescriptor": False}
    check(1, "incomplete feature coverage")  # the reporting struct is present
    del structs["VkPhysicalDeviceVulkan14Features"]
    del probe["capabilities"]["device"]["extensions"]["VK_KHR_shader_expect_assume"]
    check(1, "extension VK_KHR_shader_expect_assume")  # legacy mode still checks extensions
    probe["capabilities"]["device"]["extensions"]["VK_KHR_shader_expect_assume"] = 1
    structs["VkPhysicalDeviceShaderExpectAssumeFeaturesKHR"] = shader
    structs["VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR"] = layouts

    probe["capabilities"]["device"]["extensions"]["VK_EXT_new"] = 1
    probe["capabilities"]["device"]["formats"]["VK_FORMAT_TEST"]["properties"]["optimalTilingFeatures"] = []
    check(1, "format VK_FORMAT_TEST SAMPLED_IMAGE")
    probe["capabilities"]["device"]["formats"]["VK_FORMAT_TEST"]["properties"]["optimalTilingFeatures"] = [
        "VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT"]
    check(0, "new item")
    del core["geometryShader"]
    check(0, "complete pass", strict)  # unsupported features are outside the advertised baseline
    probe["capabilities"]["device"]["formats"] = {}
    check(1, "incomplete probe")
    print("feature-matrix selftest: OK")
