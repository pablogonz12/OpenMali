#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inventory captured write candidates for one VkDeviceMemory allocation.

This is a conservative event inventory, not a Vulkan execution or lifetime
tracker. Handles the legacy bind and descriptor forms in converted JSONL.
"""
import argparse
import collections
import json
from pathlib import Path

WRITABLE_BUFFER = {
    "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER",
    "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC",
}
WRITABLE_VIEW = {"VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER",
                 "VK_DESCRIPTOR_TYPE_STORAGE_IMAGE"}


def audit(rows, memory_id):
    aliases = {"buffer": set(), "image": set()}
    bindings = []
    events = []
    counts = collections.Counter()
    for row in rows:
        f = row.get("function") or row.get("meta") or {}
        name = f.get("name")
        if not name or f.get("return", "VK_SUCCESS") != "VK_SUCCESS":
            continue
        a, i = f.get("args", {}), row.get("index")
        counts[name] += 1
        events.append((name, a, i))
        if name in ("vkBindBufferMemory", "vkBindImageMemory") and a["memory"] == memory_id:
            kind = "buffer" if name == "vkBindBufferMemory" else "image"
            aliases[kind].add(a[kind])
            bindings.append({"event": i, "kind": kind, "object": a[kind],
                             "offset": a["memoryOffset"]})

    templates = {}
    candidates = []
    limitations = set()
    # Global operation counts, not a claim that those operations target this memory.
    gpu_ops = {n: c for n, c in counts.items() if n.startswith((
        "vkCmdCopy", "vkCmdBlit", "vkCmdResolve", "vkCmdClear", "vkCmdFill",
        "vkCmdUpdate", "vkCmdDispatch", "vkCmdTraceRays", "vkCmdBuild",
        "vkCmdBeginTransformFeedback", "vkCmdDraw", "vkCmdBeginRendering",
        "vkCmdBeginRenderPass"))}
    def record(i, name, kind, obj=None):
        candidates.append({"event": i, "name": name, "kind": kind, "object": obj})

    def buffers(i, name, infos):
        for info in infos:
            if info.get("buffer") in aliases["buffer"]:
                record(i, name, "writable_buffer_descriptor", info["buffer"])

    for name, a, i in events:
        if name in ("vkCreateDescriptorUpdateTemplate", "vkCreateDescriptorUpdateTemplateKHR"):
            templates[a["pDescriptorUpdateTemplate"]] = a["pCreateInfo"]["pDescriptorUpdateEntries"]
        elif name == "vkUpdateDescriptorSets":
            for write in a.get("pDescriptorWrites") or []:
                dtype = write["descriptorType"]
                if dtype in WRITABLE_BUFFER:
                    buffers(i, name, write.get("pBufferInfo") or [])
                elif dtype in WRITABLE_VIEW:
                    limitations.add("storage image/texel views not resolved")
            if a.get("descriptorCopyCount"):
                limitations.add("descriptor copies not resolved")
        elif name in ("vkUpdateDescriptorSetWithTemplate", "vkUpdateDescriptorSetWithTemplateKHR"):
            entries = templates.get(a["descriptorUpdateTemplate"])
            if entries is None:
                limitations.add("missing descriptor template")
                continue
            types = {e["descriptorType"] for e in entries}
            if types & WRITABLE_BUFFER:
                # May include read-only buffer entries in a mixed template.
                buffers(i, name, a["pData"].get("bufferInfos") or [])
            if types & WRITABLE_VIEW:
                limitations.add("storage image/texel template views not resolved")
        elif name.startswith(("vkBindBufferMemory2", "vkBindImageMemory2",
                              "vkCmdPushDescriptor", "vkGetDescriptorEXT",
                              "vkCmdBindDescriptorBuffers")):
            limitations.add("unsupported form: " + name)
        elif name.startswith(("vkCmdCopy", "vkCmdBlit", "vkCmdResolve",
                              "vkCmdClear", "vkCmdFill", "vkCmdUpdate")):
            # Legacy and *2 commands use top-level or one nested info struct.
            for info in [a] + [v for v in a.values() if isinstance(v, dict)]:
                for key, kind in (("dstBuffer", "buffer"), ("dstImage", "image"),
                                  ("image", "image")):
                    if info.get(key) in aliases[kind]:
                        record(i, name, "explicit_destination", info[key])
    return {"memory": memory_id, "bindings": bindings,
            "gpu_operation_counts": gpu_ops, "candidates": candidates,
            "limitations": sorted(limitations),
            "mapped_fill_events": sum(n == "FillMemoryCommand" and a["memory_id"] == memory_id
                                      for n, a, _ in events)}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("trace", type=Path)
    p.add_argument("--memory-id", type=int, required=True)
    a = p.parse_args()
    with a.trace.open() as stream:
        result = audit((json.loads(line) for line in stream), a.memory_id)
    print(json.dumps(result, indent=2, sort_keys=True))
    return 0 if result["bindings"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
